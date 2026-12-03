/* Android 17 libsync no longer exports the sw_sync calls to vendor code (from system/core/libsync/sync.c). */
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/types.h>
#include <sw_sync.h>

struct sw_sync_create_fence_data {
  __u32 value;
  char name[32];
  __s32 fence;
};
#define SW_SYNC_IOC_CREATE_FENCE _IOWR('W', 0, struct sw_sync_create_fence_data)
#define SW_SYNC_IOC_INC _IOW('W', 1, __u32)

int sw_sync_timeline_create(void) {
  int fd = open("/sys/kernel/debug/sync/sw_sync", O_RDWR);
  if (fd < 0) fd = open("/dev/sw_sync", O_RDWR);
  return fd;
}

int sw_sync_timeline_inc(int fd, unsigned count) {
  __u32 arg = count;
  return ioctl(fd, SW_SYNC_IOC_INC, &arg);
}

int sw_sync_fence_create(int fd, const char *name, unsigned value) {
  struct sw_sync_create_fence_data data;
  data.value = value;
  strlcpy(data.name, name, sizeof(data.name));
  if (ioctl(fd, SW_SYNC_IOC_CREATE_FENCE, &data) < 0) return -1;
  return data.fence;
}
