# mesa-sgx: EGL programs load only the sgx glvnd vendor where powervr_sgx
# drives a render node. glvnd's EGL loads every vendor it finds, and Debian's
# brings its libgallium and LLVM into every program. Without the device this
# sets nothing and Debian's Mesa serves as before; a value already set (by the
# user, or environment.d) is kept. Sourced by sh: builtins and a glob only.
# MESA_SGX_SYSFS replaces /sys, for tests.
if [ -z "${__EGL_VENDOR_LIBRARY_FILENAMES+x}" ]; then
	for _sgx_ue in "${MESA_SGX_SYSFS:-/sys}"/class/drm/renderD*/device/uevent; do
		[ -r "$_sgx_ue" ] || continue
		while IFS= read -r _sgx_l; do
			case $_sgx_l in
			DRIVER=powervr_sgx | DRIVER=powervr_sgx.*)
				for _sgx_j in /etc/glvnd/egl_vendor.d/10_sgx.json /etc/glvnd/egl_vendor.d/10_sgx_i386.json; do
					[ -e "$_sgx_j" ] && __EGL_VENDOR_LIBRARY_FILENAMES=${__EGL_VENDOR_LIBRARY_FILENAMES:+$__EGL_VENDOR_LIBRARY_FILENAMES:}$_sgx_j
				done
				[ -n "${__EGL_VENDOR_LIBRARY_FILENAMES:-}" ] && export __EGL_VENDOR_LIBRARY_FILENAMES
				break 2
				;;
			esac
		done < "$_sgx_ue"
	done
	unset _sgx_ue _sgx_l _sgx_j
fi
