#!/usr/bin/python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
# gtkstack.py [transition] [seconds]: a GTK3 window with a GtkStack of three
# pages of widgets (labels, buttons, a list, an image), switched every second
# with the given transition (crossfade, slide-left, ...; default crossfade),
# as Mint's Software Manager switches its pages. Prints the frames GTK drew
# during transitions and their mean and worst interval, from the frame clock.
import sys, time
import gi
gi.require_version("Gtk", "3.0")
from gi.repository import Gtk, GLib

trans = sys.argv[1] if len(sys.argv) > 1 else "crossfade"
secs = float(sys.argv[2]) if len(sys.argv) > 2 else 20
T = {"crossfade": Gtk.StackTransitionType.CROSSFADE,
     "slide-left": Gtk.StackTransitionType.SLIDE_LEFT_RIGHT,
     "over": Gtk.StackTransitionType.OVER_LEFT_RIGHT,
     "none": Gtk.StackTransitionType.NONE}[trans]

w = Gtk.Window(title="gtkstack")
w.set_default_size(900, 540)
st = Gtk.Stack()
st.set_transition_type(T)
st.set_transition_duration(500)
for p in range(3):
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
    box.pack_start(Gtk.Label(label=f"<big><b>Page {p}</b></big>", use_markup=True), False, False, 8)
    grid = Gtk.FlowBox()
    for i in range(24):
        b = Gtk.Button(label=f"Application {p}.{i}")
        b.set_image(Gtk.Image.new_from_icon_name(["system-software-install", "folder", "text-x-generic"][i % 3], Gtk.IconSize.DIALOG))
        b.set_always_show_image(True)
        grid.add(b)
    sw = Gtk.ScrolledWindow()
    sw.add(grid)
    box.pack_start(sw, True, True, 0)
    st.add_named(box, str(p))
w.add(st)
w.connect("destroy", Gtk.main_quit)
w.show_all()

frames = []
def tick(widget, clock):
    if st.get_transition_running():
        frames.append(clock.get_frame_time())
    return True
st.add_tick_callback(tick)

page = [0]
def switch():
    page[0] = (page[0] + 1) % 3
    st.set_visible_child_name(str(page[0]))
    return True
GLib.timeout_add(1000, switch)

def done():
    ivs = [b - a for a, b in zip(frames, frames[1:]) if b - a < 400000]
    n = len(frames)
    switches = int(secs) - 1
    if ivs:
        print(f"gtkstack {trans}: {n} frames in {switches} transitions ({n / max(switches, 1):.1f} a transition), "
              f"interval mean {sum(ivs) / len(ivs) / 1000:.1f} ms, worst {max(ivs) / 1000:.1f} ms", flush=True)
    else:
        print(f"gtkstack {trans}: {n} frames", flush=True)
    Gtk.main_quit()
GLib.timeout_add(int(secs * 1000), done)
Gtk.main()
