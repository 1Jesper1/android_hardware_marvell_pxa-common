/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * IIO Sensors HAL for Marvell PXA988 / PXA986
 * (Bosch BMA255 accelerometer, BMC150 magnetometer)
 */

#define LOG_TAG "sensors.pxa988"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <hardware/hardware.h>
#include <hardware/sensors.h>
#include <log/log.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define IIO_SYSFS_DIR   "/sys/bus/iio/devices"
#define TARGET_IIO_NAME "bma255"
#define MAGN_IIO_NAME   "bmc150_magn"
#define ACCEL_HANDLE    0
#define MAGN_HANDLE     1
#define NUM_SENSORS     2
#define MAGN_MIN_DELAY_US 50000 /* 20 Hz */
/* Span each axis must have seen before the hard-iron offset is trusted */
#define MAGN_CAL_SPAN_UT 40.0f
#define MIN_DELAY_US    10000    /* 100 Hz */
#define MAX_DELAY_US    1000000  /* 1 Hz */
#define DEFAULT_DELAY_NS (200000000LL) /* 200 ms */

struct pxa_sensor_state {
    bool present;
    bool enabled;
    int flush_pending;
    int64_t period_ns;
    int64_t next_ns;
    int fd[3];
    float scale;
};

struct pxa_sensors_context {
    struct sensors_poll_device_1 device;

    pthread_mutex_t lock;
    pthread_cond_t cond;

    struct pxa_sensor_state sensor[NUM_SENSORS];
    float mount_matrix[9];

    /* Hard-iron calibration, microtesla */
    float mag_min[3];
    float mag_max[3];
    bool mag_seen;
};

static const struct sensor_t s_all_sensors[NUM_SENSORS] = {
    {
        .name = "BMA255 3-axis Accelerometer",
        .vendor = "Bosch Sensortec",
        .version = 1,
        .handle = ACCEL_HANDLE,
        .type = SENSOR_TYPE_ACCELEROMETER,
        .maxRange = 19.6133f,
        .resolution = 0.00958f,
        .power = 0.13f,
        .minDelay = MIN_DELAY_US,
        .fifoReservedEventCount = 0,
        .fifoMaxEventCount = 0,
        .stringType = SENSOR_STRING_TYPE_ACCELEROMETER,
        .requiredPermission = "",
        .maxDelay = MAX_DELAY_US,
        .flags = SENSOR_FLAG_CONTINUOUS_MODE,
        .reserved = {0},
    },
    {
        .name = "BMC150 3-axis Magnetometer",
        .vendor = "Bosch Sensortec",
        .version = 1,
        .handle = MAGN_HANDLE,
        .type = SENSOR_TYPE_MAGNETIC_FIELD,
        .maxRange = 1300.0f,
        .resolution = 0.0625f,
        .power = 0.5f,
        .minDelay = MAGN_MIN_DELAY_US,
        .fifoReservedEventCount = 0,
        .fifoMaxEventCount = 0,
        .stringType = SENSOR_STRING_TYPE_MAGNETIC_FIELD,
        .requiredPermission = "",
        .maxDelay = MAX_DELAY_US,
        .flags = SENSOR_FLAG_CONTINUOUS_MODE,
        .reserved = {0},
    },
};

/* Filled at open with the sensors found. An empty list is valid: failing to
 * open makes the service crash-loop and system_server wait for it forever. */
static struct sensor_t s_sensor_list[NUM_SENSORS];
static int s_sensor_count;

static int64_t get_boottime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int read_sysfs_str(const char *path, char *buf, size_t len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;

    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n < 0)
        return -errno;

    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
        buf[--n] = '\0';
    return 0;
}

static int read_fd_int(int fd, int *out) {
    char buf[32];
    if (fd < 0)
        return -EBADF;
    if (lseek(fd, 0, SEEK_SET) < 0)
        return -errno;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    if (n <= 0)
        return -EIO;
    buf[n] = '\0';
    *out = atoi(buf);
    return 0;
}

/* Open the three raw channels of the IIO device with the given name. */
static int open_iio(const char *want, const char *chan, char *dev_path,
                    size_t len, struct pxa_sensor_state *st) {
    DIR *dir = opendir(IIO_SYSFS_DIR);
    if (!dir) {
        ALOGE("Failed to open %s: %s", IIO_SYSFS_DIR, strerror(errno));
        return -errno;
    }

    struct dirent *ent;
    char path[320];
    char name[64];
    int found = 0;

    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "iio:device", 10) != 0)
            continue;

        snprintf(path, sizeof(path), "%s/%s/name", IIO_SYSFS_DIR, ent->d_name);
        if (read_sysfs_str(path, name, sizeof(name)) == 0 &&
            strcmp(name, want) == 0) {
            snprintf(dev_path, len, "%s/%s", IIO_SYSFS_DIR, ent->d_name);
            found = 1;
            break;
        }
    }
    closedir(dir);

    if (!found) {
        ALOGW("IIO device '%s' not found", want);
        return -ENODEV;
    }

    static const char axis[3] = { 'x', 'y', 'z' };
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/in_%s_%c_raw", dev_path, chan, axis[i]);
        st->fd[i] = open(path, O_RDONLY);
        if (st->fd[i] < 0) {
            ALOGE("Failed to open %s: %s", path, strerror(errno));
            return -EACCES;
        }
    }

    char buf[32];
    snprintf(path, sizeof(path), "%s/in_%s_scale", dev_path, chan);
    if (read_sysfs_str(path, buf, sizeof(buf)) == 0)
        st->scale = strtof(buf, NULL);

    st->present = true;
    ALOGI("Initialized %s at %s (scale=%f)", want, dev_path, st->scale);
    return 0;
}

static void find_sensors(struct pxa_sensors_context *ctx) {
    char dev[256];
    char path[320];
    char buf[128];

    /* Mount matrix defaults to identity */
    ctx->mount_matrix[0] = ctx->mount_matrix[4] = ctx->mount_matrix[8] = 1.0f;

    ctx->sensor[ACCEL_HANDLE].scale = 0.0095768f;
    if (open_iio(TARGET_IIO_NAME, "accel", dev, sizeof(dev),
                 &ctx->sensor[ACCEL_HANDLE]) == 0) {
        snprintf(path, sizeof(path), "%s/in_accel_mount_matrix", dev);
        if (read_sysfs_str(path, buf, sizeof(buf)) == 0) {
            float m[9];
            if (sscanf(buf, "%f , %f , %f ; %f , %f , %f ; %f , %f , %f",
                       &m[0], &m[1], &m[2], &m[3], &m[4], &m[5],
                       &m[6], &m[7], &m[8]) == 9)
                memcpy(ctx->mount_matrix, m, sizeof(m));
            else
                ALOGW("Failed to parse mount_matrix: '%s'", buf);
        }
    }

    /* IIO reports gauss: 1/16 uT per count */
    ctx->sensor[MAGN_HANDLE].scale = 0.000625f;
    open_iio(MAGN_IIO_NAME, "magn", dev, sizeof(dev),
             &ctx->sensor[MAGN_HANDLE]);

    s_sensor_count = 0;
    for (int i = 0; i < NUM_SENSORS; i++) {
        if (!ctx->sensor[i].present)
            continue;
        s_sensor_list[s_sensor_count] = s_all_sensors[i];
        if (i == ACCEL_HANDLE)
            s_sensor_list[s_sensor_count].resolution = ctx->sensor[i].scale;
        s_sensor_count++;
    }
}

static bool valid_handle(int handle) {
    return handle >= 0 && handle < NUM_SENSORS;
}

static int pxa_activate(struct sensors_poll_device_t *dev, int handle, int enabled) {
    struct pxa_sensors_context *ctx = (struct pxa_sensors_context *)dev;
    if (!valid_handle(handle))
        return -EINVAL;

    pthread_mutex_lock(&ctx->lock);
    ctx->sensor[handle].enabled = (enabled != 0);
    ctx->sensor[handle].next_ns = 0;
    pthread_cond_broadcast(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

static int pxa_set_delay(struct sensors_poll_device_t *dev, int handle, int64_t ns) {
    struct pxa_sensors_context *ctx = (struct pxa_sensors_context *)dev;
    if (!valid_handle(handle))
        return -EINVAL;

    int64_t min_ns = (int64_t)s_all_sensors[handle].minDelay * 1000LL;
    int64_t max_ns = (int64_t)MAX_DELAY_US * 1000LL;
    if (ns < min_ns)
        ns = min_ns;
    else if (ns > max_ns)
        ns = max_ns;

    pthread_mutex_lock(&ctx->lock);
    ctx->sensor[handle].period_ns = ns;
    ctx->sensor[handle].next_ns = 0;
    pthread_cond_broadcast(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

static int pxa_batch(struct sensors_poll_device_1 *dev, int handle, int flags,
                     int64_t sampling_period_ns, int64_t max_report_latency_ns) {
    (void)flags;
    (void)max_report_latency_ns;
    return pxa_set_delay(&dev->v0, handle, sampling_period_ns);
}

static int pxa_flush(struct sensors_poll_device_1 *dev, int handle) {
    struct pxa_sensors_context *ctx = (struct pxa_sensors_context *)dev;
    if (!valid_handle(handle))
        return -EINVAL;

    pthread_mutex_lock(&ctx->lock);
    if (!ctx->sensor[handle].enabled) {
        pthread_mutex_unlock(&ctx->lock);
        return -EINVAL;
    }
    ctx->sensor[handle].flush_pending++;
    pthread_cond_broadcast(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

static int read_event(struct pxa_sensors_context *ctx, int handle,
                      sensors_event_t *ev) {
    struct pxa_sensor_state *st = &ctx->sensor[handle];
    int raw[3];

    for (int i = 0; i < 3; i++) {
        if (read_fd_int(st->fd[i], &raw[i]) < 0)
            return -EIO;
    }

    memset(ev, 0, sizeof(*ev));
    ev->version = sizeof(sensors_event_t);
    ev->sensor = handle;
    ev->timestamp = get_boottime_ns();

    if (handle == ACCEL_HANDLE) {
        float a[3];
        for (int i = 0; i < 3; i++)
            a[i] = raw[i] * st->scale;
        const float *m = ctx->mount_matrix;
        /* Convert from the DTS landscape IIO mount-matrix (power/vol UP = -Y,
         * Samsung logo/portrait top = +X) into Android's natural portrait
         * sensor frame (+X = right, +Y = up, +Z = out of screen). */
        float mx = m[0] * a[0] + m[1] * a[1] + m[2] * a[2];
        float my = m[3] * a[0] + m[4] * a[1] + m[5] * a[2];
        float mz = m[6] * a[0] + m[7] * a[1] + m[8] * a[2];
        ev->type = SENSOR_TYPE_ACCELEROMETER;
        ev->acceleration.x = -my;
        ev->acceleration.y = mx;
        ev->acceleration.z = mz;
        ev->acceleration.status = SENSOR_STATUS_ACCURACY_HIGH;
        return 0;
    }

    /* The magnetometer driver has no mount matrix: apply Samsung's placement
     * P6 (x, -y, -z), the same as the accelerometer ends up with. */
    float u[3] = {
        raw[0] * st->scale * 100.0f,
        -raw[1] * st->scale * 100.0f,
        -raw[2] * st->scale * 100.0f,
    };
    bool calibrated = true;
    for (int i = 0; i < 3; i++) {
        if (!ctx->mag_seen || u[i] < ctx->mag_min[i])
            ctx->mag_min[i] = u[i];
        if (!ctx->mag_seen || u[i] > ctx->mag_max[i])
            ctx->mag_max[i] = u[i];
        if (ctx->mag_max[i] - ctx->mag_min[i] < MAGN_CAL_SPAN_UT)
            calibrated = false;
    }
    ctx->mag_seen = true;
    if (calibrated) {
        for (int i = 0; i < 3; i++)
            u[i] -= (ctx->mag_max[i] + ctx->mag_min[i]) / 2.0f;
    }

    ev->type = SENSOR_TYPE_MAGNETIC_FIELD;
    ev->magnetic.x = u[0];
    ev->magnetic.y = u[1];
    ev->magnetic.z = u[2];
    ev->magnetic.status = calibrated ? SENSOR_STATUS_ACCURACY_MEDIUM
                                     : SENSOR_STATUS_UNRELIABLE;
    return 0;
}

static int pxa_poll(struct sensors_poll_device_t *dev, sensors_event_t *data, int count) {
    struct pxa_sensors_context *ctx = (struct pxa_sensors_context *)dev;
    if (count <= 0)
        return -EINVAL;

    pthread_mutex_lock(&ctx->lock);
    for (;;) {
        int n = 0;
        int64_t now = get_boottime_ns();
        int64_t wait_ns = -1;

        for (int h = 0; h < NUM_SENSORS && n < count; h++) {
            struct pxa_sensor_state *st = &ctx->sensor[h];

            if (st->flush_pending > 0) {
                st->flush_pending--;
                memset(&data[n], 0, sizeof(data[n]));
                data[n].version = META_DATA_VERSION;
                data[n].type = SENSOR_TYPE_META_DATA;
                data[n].meta_data.what = META_DATA_FLUSH_COMPLETE;
                data[n].meta_data.sensor = h;
                n++;
                continue;
            }
            if (!st->enabled || !st->present)
                continue;
            if (st->next_ns <= now) {
                st->next_ns = now + st->period_ns;
                if (read_event(ctx, h, &data[n]) == 0)
                    n++;
            }
            int64_t left = st->next_ns - now;
            if (wait_ns < 0 || left < wait_ns)
                wait_ns = left;
        }

        if (n > 0) {
            pthread_mutex_unlock(&ctx->lock);
            return n;
        }

        if (wait_ns < 0) {
            pthread_cond_wait(&ctx->cond, &ctx->lock);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            int64_t target = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec + wait_ns;
            ts.tv_sec = target / 1000000000LL;
            ts.tv_nsec = target % 1000000000LL;
            pthread_cond_timedwait(&ctx->cond, &ctx->lock, &ts);
        }
    }
}

static int pxa_close(struct hw_device_t *dev) {
    struct pxa_sensors_context *ctx = (struct pxa_sensors_context *)dev;
    if (ctx) {
        for (int h = 0; h < NUM_SENSORS; h++) {
            for (int i = 0; i < 3; i++) {
                if (ctx->sensor[h].fd[i] >= 0)
                    close(ctx->sensor[h].fd[i]);
            }
        }
        pthread_cond_destroy(&ctx->cond);
        pthread_mutex_destroy(&ctx->lock);
        free(ctx);
    }
    return 0;
}

static int pxa_get_sensors_list(struct sensors_module_t *module,
                                struct sensor_t const **list) {
    (void)module;
    *list = s_sensor_list;
    return s_sensor_count;
}

static int pxa_open_sensors(const struct hw_module_t *module, const char *id,
                            struct hw_device_t **device) {
    (void)id;
    struct pxa_sensors_context *ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return -ENOMEM;

    for (int h = 0; h < NUM_SENSORS; h++) {
        for (int i = 0; i < 3; i++)
            ctx->sensor[h].fd[i] = -1;
        ctx->sensor[h].period_ns = DEFAULT_DELAY_NS;
    }

    pthread_mutex_init(&ctx->lock, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&ctx->cond, &attr);
    pthread_condattr_destroy(&attr);

    find_sensors(ctx);
    if (!s_sensor_count)
        ALOGW("No sensors found, reporting an empty list");

    ctx->device.common.tag = HARDWARE_DEVICE_TAG;
    ctx->device.common.version = SENSORS_DEVICE_API_VERSION_1_3;
    ctx->device.common.module = (struct hw_module_t *)module;
    ctx->device.common.close = pxa_close;
    ctx->device.activate = pxa_activate;
    ctx->device.setDelay = pxa_set_delay;
    ctx->device.poll = pxa_poll;
    ctx->device.batch = pxa_batch;
    ctx->device.flush = pxa_flush;

    *device = &ctx->device.common;
    return 0;
}

static struct hw_module_methods_t s_sensors_module_methods = {
    .open = pxa_open_sensors,
};

struct sensors_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = SENSORS_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = SENSORS_HARDWARE_MODULE_ID,
        .name = "PXA988 IIO Sensors HAL",
        .author = "samsung-goya",
        .methods = &s_sensors_module_methods,
    },
    .get_sensors_list = pxa_get_sensors_list,
};
