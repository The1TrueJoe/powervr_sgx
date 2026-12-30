# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""powervr-sgx-detect against fake /sys, /proc and dpkg trees, one per device family.

    python3 tools/detect/test_detect.py
"""

import importlib.machinery
import importlib.util
import io
import json
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "..", "..", "docs", "data", "cores.json")
_loader = importlib.machinery.SourceFileLoader("detect", os.path.join(HERE, "powervr-sgx-detect"))
_spec = importlib.util.spec_from_loader("detect", _loader)
detect = importlib.util.module_from_spec(_spec)
_loader.exec_module(detect)

REPO_SOURCES = "Types: deb\nURIs: https://telaak.dev/powervr_sgx\nSuites: trixie\n"
HELPERS = "CONFIG_DRM_GPUVM=m\nCONFIG_DRM_EXEC=m\nCONFIG_DRM_SCHED=m\nCONFIG_DRM_GEM_SHMEM_HELPER=m\n"


class Tree:
    def __init__(self, root):
        self.root = root

    def file(self, p, text="", mode="w"):
        full = os.path.join(self.root, p.lstrip("/"))
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, mode) as f:
            f.write(text)
        return self

    def link(self, p, target):
        full = os.path.join(self.root, p.lstrip("/"))
        os.makedirs(os.path.dirname(full), exist_ok=True)
        os.symlink(target, full)
        return self

    def kernel(self, rel, config=HELPERS, module=None, aliases=()):
        self.file("/proc/sys/kernel/osrelease", rel + "\n")
        self.file("/boot/config-" + rel, config)
        if module:
            self.file("/lib/modules/%s/%s" % (rel, module), "")
        self.file("/lib/modules/%s/modules.alias" % rel,
                  "".join("alias %s powervr_sgx\n" % a for a in aliases))
        return self

    def pci(self, slot, vendor, device, driver=None):
        base = "/sys/bus/pci/devices/" + slot
        self.file(base + "/vendor", "0x%04x\n" % vendor).file(base + "/device", "0x%04x\n" % device)
        if driver:
            self.link(base + "/driver", "../../../bus/pci/drivers/" + driver)
        return self

    def dt(self, node, *compat):
        return self.file("/sys/firmware/devicetree/base/%s/compatible" % node, "\0".join(compat) + "\0")

    def dpkg(self, arch, **pkgs):
        blocks = ["Package: %s\nStatus: install ok installed\nArchitecture: %s\nVersion: %s\n" % (
            p.split(":")[0], (p.split(":") + ["all"])[1], v) for p, v in pkgs.items()]
        self.file("/var/lib/dpkg/status", "\n".join(blocks))
        return self.file("/var/lib/dpkg/arch", arch + "\n")

    def loaded(self, *mods):
        self.file("/proc/modules", "".join("%s 1 0 - Live 0x0\n" % m for m in mods))
        for m in mods:
            self.file("/sys/module/%s/initstate" % m, "live\n")
        return self

    def render(self, n="renderD128"):
        return self.link("/sys/class/drm/%s/device/driver" % n, "../../../../bus/x/drivers/powervr_sgx")

    def firmware(self, name):
        return self.file("/lib/firmware/powervr_sgx/" + name, "SGX5UKRN")


def run(root, *args):
    out = io.StringIO()
    with redirect_stdout(out):
        rc = detect.main(["--root", root, "--data", DATA] + list(args))
    return rc, out.getvalue()


def report(root):
    rc, out = run(root, "--json")
    gpus = json.loads(out)["gpus"]
    return rc, gpus


class Data(unittest.TestCase):
    def test_missing_data_file(self):
        with self.assertRaises(SystemExit) as e:
            detect.load_data(os.path.join(HERE, "no-such-cores.json"))
        self.assertIn("no such file", str(e.exception.code))

    def test_references(self):
        with open(DATA) as f:
            d = json.load(f)
        cores = {c["id"] for c in d["cores"]}
        fams = {f["id"] for f in d["families"]}
        for c in d["cores"]:
            self.assertIn(c["tier"], d["tiers"], c["id"])
        for f in d["families"]:
            self.assertIn(f["kernel"], ("sgx-kernel", "dkms", "none"), f["id"])
            # the page the tool and docs/CHIPS.md link to
            self.assertTrue(os.path.isfile(os.path.join(HERE, "..", "..", "docs", "devices", f["id"] + ".md")), f["id"])
        for ch in d["chips"]:
            self.assertIn(ch["core"], cores, ch["name"])
            self.assertTrue(ch["family"] is None or ch["family"] in fams, ch["name"])
            # only a wanted or bring-up core's chip may have no ID mainline Linux knows
            if {c["id"]: c["tier"] for c in d["cores"]}[ch["core"]] not in ("wanted", "bring-up"):
                self.assertTrue(ch.get("pci") or ch.get("dt"), ch["name"])
            for p in ch.get("pci", []):
                self.assertRegex(p, r"^[0-9a-f]{4}:[0-9a-f]{4}(-[0-9a-f]{4})?$")


class Families(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.t = Tree(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_nothing(self):
        self.t.kernel("6.12.48+deb13-amd64").pci("0000:00:02.0", 0x8086, 0x0046, "i915")
        rc, out = run(self.tmp.name)
        self.assertEqual(rc, 2)
        self.assertIn("No PowerVR SGX found", out)

    def test_cedarview_debian_kernel(self):
        (self.t.kernel("6.12.48+deb13-amd64").pci("0000:00:02.0", 0x8086, 0x0be1, "gma500_gfx")
         .loaded("gma500_gfx").dpkg("amd64", **{"libc6:amd64": "2.41-12"})
         .file("/proc/cpuinfo", "flags\t\t: fpu lm pae\n"))
        rc, g = report(self.tmp.name)
        self.assertEqual(rc, 1)
        self.assertEqual(g[0]["core"], "SGX545")
        self.assertEqual(g[0]["tier"], "supported")
        text = " ".join(g[0]["problems"])
        self.assertIn("without our change", text)
        self.assertIn("our kernel package", text)
        self.assertIn("sudo apt install powervr-sgx", g[0]["steps"])
        self.assertTrue(any("apt repository" in s for s in g[0]["steps"]))

    def test_cedarview_sgx_kernel_installed_not_running(self):
        (self.t.kernel("6.12.48+deb13-amd64").pci("0000:00:02.0", 0x8086, 0x0be1, "gma500_gfx")
         .loaded("gma500_gfx").firmware("sgx545.usse").file("/etc/apt/sources.list.d/powervr-sgx.sources", REPO_SOURCES)
         .dpkg("amd64", **{"linux-image-7.3.3-sgx:amd64": "7.3.3-sgx0.4.0", "mesa-sgx:amd64": "26.2.5+sgx0.4.0",
                           "powervr-sgx-firmware": "0.4.0"}))
        rc, g = report(self.tmp.name)
        self.assertEqual(rc, 1)
        self.assertIn("is installed but not running", " ".join(g[0]["problems"]))
        self.assertFalse(any("apt repository" in s for s in g[0]["steps"]))

    def test_cedarview_all_set(self):
        rel = "7.3.3-sgx"
        (self.t.kernel(rel, HELPERS + "CONFIG_DRM_POWERVR_SGX=m\nCONFIG_DRM_POWERVR_SGX_GMA500=y\n",
                       "kernel/drivers/gpu/drm/powervr_sgx/powervr_sgx.ko.xz",
                       ["auxiliary:gma500_gfx.sgx", "pci:v00008086d0000089Bsv*sd*bc*sc*i*"])
         .pci("0000:00:02.0", 0x8086, 0x0be1, "gma500_gfx").loaded("gma500_gfx", "powervr_sgx")
         .link("/sys/bus/auxiliary/devices/gma500_gfx.sgx.0/driver", "../../../bus/auxiliary/drivers/powervr_sgx")
         .render().firmware("sgx545.usse")
         .dpkg("amd64", **{"linux-image-7.3.3-sgx:amd64": "7.3.3-sgx0.4.0", "mesa-sgx:amd64": "26.2.5+sgx0.4.0",
                           "mesa-sgx:i386": "26.2.5+sgx0.4.0"}))
        rc, out = run(self.tmp.name)
        self.assertEqual(rc, 0, out)
        self.assertIn("All set", out)
        self.assertIn("Optional: Experimental H.264 decoding", out)
        self.assertIn("sudo apt install powervr-sgx-video", out)
        self.assertIn("/docs/video/", out)

    def test_cedarview_video(self):
        rel = "7.3.3-sgx"
        (self.t.kernel(rel, HELPERS + "CONFIG_DRM_POWERVR_SGX=m\nCONFIG_DRM_POWERVR_SGX_GMA500=y\n",
                       "kernel/drivers/gpu/drm/powervr_sgx/powervr_sgx.ko.xz", ["auxiliary:gma500_gfx.sgx"])
         .pci("0000:00:02.0", 0x8086, 0x0be1, "gma500_gfx").loaded("gma500_gfx", "powervr_sgx")
         .link("/sys/bus/auxiliary/devices/gma500_gfx.sgx.0/driver", "../../../bus/auxiliary/drivers/powervr_sgx")
         .render().firmware("sgx545.usse")
         .dpkg("amd64", **{"linux-image-7.3.3-sgx:amd64": "7.3.3-sgx0.4.0", "mesa-sgx:amd64": "26.2.5+sgx0.4.0",
                           "powervr-sgx-video:amd64": "0.4.0"}))
        rc, g = report(self.tmp.name)
        self.assertEqual(rc, 0)
        self.assertEqual(g[0]["optional"][0]["package"], "powervr-sgx-video")
        self.assertIn("gma500_gfx.msvdx=1", g[0]["optional"][0]["state"])
        self.t.file("/dev/cedar-msvdx")
        rc, g = report(self.tmp.name)
        self.assertEqual(g[0]["optional"][0]["state"], "Installed and on.")

    def test_cedarview_32bit_only(self):
        (self.t.kernel("6.1.0-40-686-pae").pci("0000:00:02.0", 0x8086, 0x0be1, "gma500_gfx")
         .file("/proc/cpuinfo", "flags\t\t: fpu pae sse2\n").dpkg("i386"))
        rc, g = report(self.tmp.name)
        self.assertIn("64-bit mode is off", " ".join(g[0]["facts"]))

    def test_ce5300_stock_kernel(self):
        # Debian 13's own 6.12 takes the DKMS package
        (self.t.kernel("6.12.48+deb13-amd64").pci("0000:01:00.0", 0x8086, 0x089b).dpkg("amd64"))
        rc, g = report(self.tmp.name)
        self.assertEqual(rc, 1)
        self.assertNotIn("needs Linux", " ".join(g[0]["problems"]))
        steps = " | ".join(g[0]["steps"])
        self.assertIn("sudo apt install linux-headers-6.12.48+deb13-amd64", steps)
        self.assertIn("sudo apt install powervr-sgx-dkms powervr-sgx", steps)

    def test_ce5300_old_kernel(self):
        (self.t.kernel("6.1.0-40-amd64").pci("0000:01:00.0", 0x8086, 0x089b).dpkg("amd64"))
        rc, g = report(self.tmp.name)
        self.assertEqual(rc, 1)
        self.assertIn("needs Linux 6.8 or newer", " ".join(g[0]["problems"]))
        steps = " | ".join(g[0]["steps"])
        self.assertIn("Upgrade to Debian 13", steps)
        self.assertNotIn("trixie-backports", steps)

    def test_clovertrail_no_backports_on_i386(self):
        self.t.kernel("6.1.0-40-686", "").pci("0000:00:02.0", 0x8086, 0x08cf).dpkg("i386")
        rc, g = report(self.tmp.name)
        self.assertEqual(rc, 1)
        problems = " ".join(g[0]["problems"])
        self.assertIn("needs Linux 6.8 or newer", problems)
        self.assertIn("no 32-bit kernel", problems)
        steps = " | ".join(g[0]["steps"])
        self.assertNotIn("trixie-backports", steps + problems)
        self.assertIn("/docs/devices/clovertrail/", steps)

    def test_ce5300_missing_helpers(self):
        self.t.kernel("7.3.4+bpo-amd64", "CONFIG_DRM_SCHED=m\n").pci("0000:01:00.0", 0x8086, 0x089b).dpkg("amd64")
        rc, g = report(self.tmp.name)
        self.assertIn("CONFIG_DRM_GPUVM", " ".join(g[0]["problems"]))

    def test_ce5300_dkms_not_built(self):
        (self.t.kernel("7.3.4+bpo-amd64").pci("0000:01:00.0", 0x8086, 0x089b)
         .file("/var/lib/dkms/powervr_sgx/0.4.0/source/dkms.conf", "").dpkg("amd64"))
        rc, g = report(self.tmp.name)
        self.assertIn("not built for 7.3.4+bpo-amd64", " ".join(g[0]["problems"]))
        self.assertIn("sudo apt install linux-headers-7.3.4+bpo-amd64", g[0]["steps"])

    def test_ce5300_all_set(self):
        rel = "7.3.4+bpo-amd64"
        (self.t.kernel(rel, module="updates/dkms/powervr_sgx.ko.xz", aliases=["pci:v00008086d0000089Bsv*sd*bc*sc*i*"])
         .pci("0000:01:00.0", 0x8086, 0x089b, "powervr_sgx").loaded("powervr_sgx").render()
         .firmware("sgx545_ukernel.bin").dpkg("amd64", **{"mesa-sgx:amd64": "26.2.5+sgx0.4.0"}))
        rc, out = run(self.tmp.name)
        self.assertEqual(rc, 0, out)

    def test_omap3630_needs_option(self):
        rel = "7.3.8+bpo-armmp"
        (self.t.kernel(rel, HELPERS + "CONFIG_OF=y\n", "updates/dkms/powervr_sgx.ko.xz", ["of:N*T*Cimg,powervr-sgx530"])
         .dt("ocp/target-module@50000000/gpu@0", "ti,omap3630-gpu", "img,powervr-sgx530")
         .loaded("powervr_sgx").file("/sys/module/powervr_sgx/parameters/allow_unisolated", "N\n")
         .firmware("sgx530.usse").dpkg("armhf"))
        rc, g = report(self.tmp.name)
        self.assertEqual(g[0]["core"], "SGX530")
        self.assertEqual(g[0]["tier"], "experimental")
        self.assertIn("allow_unisolated=1", " ".join(g[0]["problems"]))
        self.assertTrue(any("options powervr_sgx allow_unisolated=1" in s for s in g[0]["steps"]))
        self.assertFalse(g[0]["options"][0]["set"])

    def test_omap3630_module_without_of(self):
        rel = "7.3.8+bpo-armmp"
        (self.t.kernel(rel, HELPERS + "CONFIG_OF=y\n", "updates/dkms/powervr_sgx.ko.xz", ["pci:v00008086d0000089Bsv*"])
         .dt("ocp/gpu@0", "ti,omap3630-gpu", "img,powervr-sgx530").dpkg("armhf"))
        rc, g = report(self.tmp.name)
        self.assertIn("built without DRM_POWERVR_SGX_OF", " ".join(g[0]["problems"]))

    def test_ce4100_bring_up(self):
        self.t.kernel("6.12.48+deb13-686-pae").pci("0000:01:02.0", 0x8086, 0x2e5b)
        rc, g = report(self.tmp.name)
        self.assertEqual(rc, 3)
        self.assertEqual(g[0]["core"], "SGX535")
        self.assertEqual(g[0]["state"], "unsupported")

    def test_text_report(self):
        self.t.kernel("6.12.48+deb13-amd64").pci("0000:01:00.0", 0x8086, 0x089b).dpkg("amd64")
        rc, out = run(self.tmp.name)
        self.assertIn("GPU:     Intel Atom CE5300", out)
        self.assertIn("What to do:", out)
        self.assertIn("/docs/devices/ce5300/", out)


if __name__ == "__main__":
    unittest.main(verbosity=2)
