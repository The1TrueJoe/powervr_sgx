/* SPDX-License-Identifier: MIT */
/*
 * Two VADisplays in one process share the decoder node. Terminating one must
 * leave the surfaces of the other usable, and no session may leave a file
 * descriptor open.
 *
 *   LIBVA_DRIVER_NAME=pvr LIBVA_DRIVERS_PATH=$PWD build/two-displays
 *
 * Needs msvdx loaded. Exit status 0 = ok.
 */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

static int drm;

static int count_fds(void)
{
	DIR *d = opendir("/proc/self/fd");
	int n = 0;

	while (d && readdir(d))
		n++;
	if (d)
		closedir(d);
	return n;
}

static VADisplay open_display(VASurfaceID *surface)
{
	VADisplay dpy = vaGetDisplayDRM(drm);
	int major, minor;

	if (vaInitialize(dpy, &major, &minor) != VA_STATUS_SUCCESS ||
	    vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 640, 480, surface, 1, NULL, 0) !=
	    VA_STATUS_SUCCESS)
		return NULL;
	return dpy;
}

/* The export asks the kernel about the BO, so a stale handle fails here. */
static int usable(VADisplay dpy, VASurfaceID surface)
{
	VADRMPRIMESurfaceDescriptor desc;

	if (vaSyncSurface(dpy, surface) != VA_STATUS_SUCCESS ||
	    vaExportSurfaceHandle(dpy, surface, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
				  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
				  &desc) != VA_STATUS_SUCCESS)
		return 0;
	for (unsigned int i = 0; i < desc.num_objects; i++)
		close(desc.objects[i].fd);
	return 1;
}

int main(void)
{
	int before = 0, after;

	drm = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	if (drm < 0)
		return 2;
	for (int round = 0; round < 5; round++) {
		VASurfaceID sa, sb;
		VADisplay a = open_display(&sa), b = open_display(&sb);

		if (!a || !b || !usable(a, sa) || !usable(b, sb)) {
			fprintf(stderr, "round %d: no surfaces to test with\n", round);
			return 2;
		}
		vaTerminate(a);
		if (!usable(b, sb)) {
			printf("FAIL: round %d: the second display lost its surface\n", round);
			return 1;
		}
		vaDestroySurfaces(b, &sb, 1);
		vaTerminate(b);
		if (round == 0)
			before = count_fds();	/* libraries have opened theirs */
	}
	after = count_fds();
	if (after != before) {
		printf("FAIL: %d file descriptors left open\n", after - before);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
