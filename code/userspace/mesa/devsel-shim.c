/* TEST-ONLY diagnostic shim (not a fix): makes drmGetDeviceFromDevId() return a
 * render-capable device when the requested dev_t has no render node, emulating
 * what a compositor *should* advertise / what a fixed Mesa would pick. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysmacros.h>
#include <stdint.h>
#include <xf86drm.h>

static int (*real_from_id)(dev_t, uint32_t, drmDevicePtr *);
static int (*real_devices2)(int, drmDevicePtr *, int);
static void (*real_free_device)(drmDevicePtr *);

static void
init(void)
{
   if (!real_from_id)
      real_from_id = dlsym(RTLD_NEXT, "drmGetDeviceFromDevId");
   if (!real_devices2)
      real_devices2 = dlsym(RTLD_NEXT, "drmGetDevices2");
   if (!real_free_device)
      real_free_device = dlsym(RTLD_NEXT, "drmFreeDevice");
}

int
drmGetDeviceFromDevId(dev_t dev_id, uint32_t flags, drmDevicePtr *device)
{
   init();
   int r = real_from_id(dev_id, flags, device);
   if (r == 0 && ((*device)->available_nodes & (1 << DRM_NODE_RENDER))) {
      fprintf(stderr, "devsel: %u:%u has render node %s (pass-through)\n",
              major(dev_id), minor(dev_id), (*device)->nodes[DRM_NODE_RENDER]);
      return 0;
   }
   if (r == 0) {
      fprintf(stderr, "devsel: %u:%u has NO render node (%s), substituting\n",
              major(dev_id), minor(dev_id),
              (*device)->nodes[DRM_NODE_PRIMARY] ? (*device)->nodes[DRM_NODE_PRIMARY] : "-");
      real_free_device(device);
   } else {
      fprintf(stderr, "devsel: %u:%u lookup failed (%d), substituting\n",
              major(dev_id), minor(dev_id), r);
   }
   *device = NULL;

   drmDevicePtr devs[16];
   int n = real_devices2(0, devs, 16);
   for (int i = 0; i < n; i++) {
      if (!*device && (devs[i]->available_nodes & (1 << DRM_NODE_RENDER))) {
         *device = devs[i];
         fprintf(stderr, "devsel: -> using %s for %u:%u\n",
                 devs[i]->nodes[DRM_NODE_RENDER], major(dev_id), minor(dev_id));
      } else {
         real_free_device(&devs[i]);
      }
   }
   return *device ? 0 : -1;
}
