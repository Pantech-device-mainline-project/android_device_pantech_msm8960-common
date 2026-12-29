/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The sensor HAL of the vendor (sensors.msm8960.so) is one of Android 4: it
 * has no version, no batch() and no flush(), it says nothing about how its
 * sensors report, and it stamps the events with the time of day. The HIDL
 * service takes nothing older than version 1.3, so this one goes between.
 */

#define LOG_TAG "sensors.dsps"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <hardware/sensors.h>
#include <log/log.h>

#define VENDOR_HAL "/vendor/lib/hw/sensors.msm8960.so"

#define MAX_SENSORS 32
#define QUEUE_LEN 512
#define READ_LEN 16

#define NS_PER_US 1000LL
#define NS_PER_MS 1000000LL
#define NS_PER_S 1000000000LL

/* The slowest rate of the sensors that report continuously, in us */
#define MAX_DELAY_US 200000
/* The range of the Yamaha magnetometers in uT, which the vendor HAL has as 0 */
#define MAG_RANGE_UT 1200.0f

struct sensor_state {
    int64_t period_ns;
    int64_t last_ns;
    bool active;
};

struct dsps_device {
    struct sensors_poll_device_1 device;
    struct sensors_poll_device_t* vendor;
    pthread_t reader;

    /* The events for poll(), from the vendor HAL and from flush() */
    pthread_mutex_t lock;
    pthread_cond_t cond;
    sensors_event_t queue[QUEUE_LEN];
    size_t head;
    size_t count;

    /* What to add to a time of the vendor HAL. For the reader only. */
    int64_t offset_ns;
    int64_t offset_at_ns;
    bool have_offset;

    /* Under control_lock, but for last_ns, which is for the reader only */
    pthread_mutex_t control_lock;
    struct sensor_state state[MAX_SENSORS];
};

static pthread_mutex_t vendor_lock = PTHREAD_MUTEX_INITIALIZER;
static struct sensors_module_t* vendor_module;
static const char* const vendor_libs[] = {
    "/vendor/lib/libsensor1.so",
    "/vendor/lib/libsensor_reg.so",
    "/vendor/lib/hw/sensors_qcom.so",
};
static struct sensor_t sensors[MAX_SENSORS];
static int32_t vendor_min_delay[MAX_SENSORS];
static int num_sensors;
/* Whether there is a DSPS with its daemon to ask for the list */
static bool vendor_open;

static int64_t now_ns(void) {
    struct timespec ts;

    clock_gettime(CLOCK_BOOTTIME, &ts);
    return ts.tv_sec * NS_PER_S + ts.tv_nsec;
}

static int sensor_index(int handle) {
    for (int i = 0; i < num_sensors; i++) {
        if (sensors[i].handle == handle) return i;
    }
    return -1;
}

static struct sensors_module_t* get_vendor_module(void) {
    pthread_mutex_lock(&vendor_lock);
    if (!vendor_module) {
        void* lib;

        /*
         * The vendor HAL closes these again when the daemon does not answer,
         * but leaves a thread behind that runs in them: keep them loaded.
         */
        for (size_t i = 0; i < sizeof(vendor_libs) / sizeof(vendor_libs[0]); i++) {
            if (!dlopen(vendor_libs[i], RTLD_NOW)) ALOGW("Cannot load %s", vendor_libs[i]);
        }

        lib = dlopen(VENDOR_HAL, RTLD_NOW);
        if (lib) vendor_module = dlsym(lib, HAL_MODULE_INFO_SYM_AS_STR);
        if (!vendor_module) ALOGE("Cannot load %s: %s", VENDOR_HAL, dlerror());
    }
    pthread_mutex_unlock(&vendor_lock);

    return vendor_module;
}

/* What a HAL of version 1.3 says of a sensor and the vendor one does not */
static void complete_sensor(struct sensor_t* s) {
    s->fifoReservedEventCount = 0;
    s->fifoMaxEventCount = 0;
    s->stringType = NULL;
    s->requiredPermission = NULL;
    memset(s->reserved, 0, sizeof(s->reserved));

    switch (s->type) {
        case SENSOR_TYPE_PROXIMITY:
            s->flags = SENSOR_FLAG_ON_CHANGE_MODE | SENSOR_FLAG_WAKE_UP;
            s->minDelay = 0;
            s->maxDelay = 0;
            break;
        case SENSOR_TYPE_LIGHT:
            s->flags = SENSOR_FLAG_ON_CHANGE_MODE;
            s->minDelay = 0;
            s->maxDelay = 0;
            break;
        default:
            s->flags = SENSOR_FLAG_CONTINUOUS_MODE;
            s->maxDelay = s->minDelay > MAX_DELAY_US ? s->minDelay : MAX_DELAY_US;
            break;
    }

    if (s->type == SENSOR_TYPE_MAGNETIC_FIELD && s->maxRange == 0.0f) s->maxRange = MAG_RANGE_UT;
}

static int dsps_get_sensors_list(struct sensors_module_t* module __unused,
                                 struct sensor_t const** list) {
    struct sensors_module_t* vendor = get_vendor_module();
    struct sensor_t const* vendor_list = NULL;
    int count;

    *list = sensors;
    if (!vendor || !vendor_open) return 0;

    pthread_mutex_lock(&vendor_lock);
    if (!num_sensors) {
        count = vendor->get_sensors_list(vendor, &vendor_list);
        for (int i = 0; i < count && num_sensors < MAX_SENSORS; i++) {
            /* The DSPS did not find the chip of a sensor without a range */
            if (vendor_list[i].minDelay == INT32_MAX) {
                ALOGW("%s is not there", vendor_list[i].name);
                continue;
            }
            vendor_min_delay[num_sensors] = vendor_list[i].minDelay;
            sensors[num_sensors] = vendor_list[i];
            complete_sensor(&sensors[num_sensors]);
            num_sensors++;
        }
    }
    count = num_sensors;
    pthread_mutex_unlock(&vendor_lock);

    return count;
}

static void queue_event(struct dsps_device* dev, const sensors_event_t* event) {
    pthread_mutex_lock(&dev->lock);
    if (dev->count == QUEUE_LEN) {
        /* No one reads: the oldest event is worth the least */
        dev->head = (dev->head + 1) % QUEUE_LEN;
        dev->count--;
    }
    dev->queue[(dev->head + dev->count) % QUEUE_LEN] = *event;
    dev->count++;
    pthread_cond_signal(&dev->cond);
    pthread_mutex_unlock(&dev->lock);
}

/*
 * The vendor HAL stamps the events with the time of day, as it was when it
 * asked the DSPS for its time. The way from there to the time since boot is
 * the smallest difference seen between an event and its arrival. It may grow
 * slowly, as the two run from different clocks, and starts over when it is
 * far off, as after the time of day was set.
 */
static int64_t to_boottime(struct dsps_device* dev, int64_t event_ns, int64_t now) {
    int64_t offset = now - event_ns;

    if (dev->have_offset) dev->offset_ns += (now - dev->offset_at_ns) / 8192;
    if (!dev->have_offset || offset < dev->offset_ns ||
        offset - dev->offset_ns > 500 * NS_PER_MS) {
        dev->offset_ns = offset;
        dev->have_offset = true;
    }
    dev->offset_at_ns = now;

    return event_ns + dev->offset_ns;
}

static void* reader_thread(void* arg) {
    struct dsps_device* dev = arg;
    sensors_event_t events[READ_LEN];

    for (;;) {
        int n = dev->vendor->poll(dev->vendor, events, READ_LEN);
        int64_t now = now_ns();

        if (n <= 0) {
            ALOGE("poll of the vendor HAL: %d", n);
            usleep(500000);
            continue;
        }

        for (int i = 0; i < n; i++) {
            int index = sensor_index(events[i].sensor);
            struct sensor_state* state;

            if (index < 0) continue;
            state = &dev->state[index];

            events[i].version = sizeof(sensors_event_t);
            events[i].type = sensors[index].type;
            events[i].flags = 0;
            events[i].timestamp = to_boottime(dev, events[i].timestamp, now);
            if (events[i].timestamp <= state->last_ns) events[i].timestamp = state->last_ns + 1;
            state->last_ns = events[i].timestamp;
            queue_event(dev, &events[i]);
        }
    }

    return NULL;
}

static int set_vendor_delay(struct dsps_device* dev, int index) {
    int64_t period_ns = dev->state[index].period_ns;
    int64_t min_ns = vendor_min_delay[index] * NS_PER_US;

    if (period_ns < min_ns) period_ns = min_ns;

    return dev->vendor->setDelay(dev->vendor, sensors[index].handle, period_ns);
}

static int dsps_activate(struct sensors_poll_device_t* device, int handle, int enabled) {
    struct dsps_device* dev = (struct dsps_device*)device;
    int index = sensor_index(handle);
    int ret;

    if (index < 0) return -EINVAL;

    pthread_mutex_lock(&dev->control_lock);
    ret = dev->vendor->activate(dev->vendor, handle, enabled);
    if (ret) {
        ALOGE("activate(%s, %d): %d", sensors[index].name, enabled, ret);
        ret = -EIO;
    } else {
        dev->state[index].active = enabled;
        if (enabled && dev->state[index].period_ns) set_vendor_delay(dev, index);
    }
    pthread_mutex_unlock(&dev->control_lock);

    return ret;
}

static int dsps_batch(struct sensors_poll_device_1* device, int handle, int flags __unused,
                      int64_t period_ns, int64_t max_latency_ns __unused) {
    struct dsps_device* dev = (struct dsps_device*)device;
    int index = sensor_index(handle);
    int ret = 0;

    if (index < 0 || period_ns < 0) return -EINVAL;

    pthread_mutex_lock(&dev->control_lock);
    dev->state[index].period_ns = period_ns;
    /* The vendor HAL takes the rate of a sensor that is on only */
    if (dev->state[index].active && set_vendor_delay(dev, index)) ret = -EIO;
    pthread_mutex_unlock(&dev->control_lock);

    return ret;
}

static int dsps_set_delay(struct sensors_poll_device_t* device, int handle, int64_t period_ns) {
    return dsps_batch((struct sensors_poll_device_1*)device, handle, 0, period_ns, 0);
}

/* There is no FIFO to empty: all there is to do is to say so */
static int dsps_flush(struct sensors_poll_device_1* device, int handle) {
    struct dsps_device* dev = (struct dsps_device*)device;
    int index = sensor_index(handle);
    sensors_event_t event;
    bool active;

    if (index < 0) return -EINVAL;

    pthread_mutex_lock(&dev->control_lock);
    active = dev->state[index].active;
    pthread_mutex_unlock(&dev->control_lock);
    if (!active) return -EINVAL;

    memset(&event, 0, sizeof(event));
    event.version = META_DATA_VERSION;
    event.type = SENSOR_TYPE_META_DATA;
    event.meta_data.what = META_DATA_FLUSH_COMPLETE;
    event.meta_data.sensor = handle;
    queue_event(dev, &event);

    return 0;
}

static int dsps_poll(struct sensors_poll_device_t* device, sensors_event_t* data, int count) {
    struct dsps_device* dev = (struct dsps_device*)device;
    int n = 0;

    if (count < 1) return -EINVAL;

    pthread_mutex_lock(&dev->lock);
    while (!dev->count) pthread_cond_wait(&dev->cond, &dev->lock);
    while (n < count && dev->count) {
        data[n++] = dev->queue[dev->head];
        dev->head = (dev->head + 1) % QUEUE_LEN;
        dev->count--;
    }
    pthread_mutex_unlock(&dev->lock);

    return n;
}

static int dsps_no_activate(struct sensors_poll_device_t* device __unused, int handle __unused,
                            int enabled __unused) {
    return -EINVAL;
}

static int dsps_no_batch(struct sensors_poll_device_1* device __unused, int handle __unused,
                         int flags __unused, int64_t period_ns __unused,
                         int64_t max_latency_ns __unused) {
    return -EINVAL;
}

static int dsps_no_flush(struct sensors_poll_device_1* device __unused, int handle __unused) {
    return -EINVAL;
}

/* The service keeps the device for as long as it lives, and so does the reader */
static int dsps_close(struct hw_device_t* device __unused) {
    return -EBUSY;
}

static int dsps_open(const struct hw_module_t* module, const char* id,
                     struct hw_device_t** device) {
    struct sensors_module_t* vendor = get_vendor_module();
    struct sensor_t const* list;
    struct dsps_device* dev;
    int ret;

    if (strcmp(id, SENSORS_HARDWARE_POLL)) return -EINVAL;

    dev = calloc(1, sizeof(*dev));
    if (!dev) return -ENOMEM;

    ret = vendor ? vendor->common.methods->open(&vendor->common, SENSORS_HARDWARE_POLL,
                                                (struct hw_device_t**)&dev->vendor)
                 : -ENODEV;
    if (ret) {
        ALOGE("open of the vendor HAL: %d, going on without sensors", ret);
        dev->vendor = NULL;
    } else {
        vendor_open = true;
        /* The reader and the calls below look the sensors up in the list */
        dsps_get_sensors_list(NULL, &list);
    }

    pthread_mutex_init(&dev->lock, NULL);
    pthread_mutex_init(&dev->control_lock, NULL);
    pthread_cond_init(&dev->cond, NULL);

    dev->device.common.tag = HARDWARE_DEVICE_TAG;
    dev->device.common.version = SENSORS_DEVICE_API_VERSION_1_3;
    dev->device.common.module = (struct hw_module_t*)module;
    dev->device.common.close = dsps_close;
    dev->device.activate = dsps_activate;
    dev->device.setDelay = dsps_set_delay;
    dev->device.poll = dsps_poll;
    dev->device.batch = dsps_batch;
    dev->device.flush = dsps_flush;

    if (!dev->vendor) {
        /* Android does not start without a sensor service, but does without sensors */
        dev->device.activate = dsps_no_activate;
        dev->device.batch = dsps_no_batch;
        dev->device.flush = dsps_no_flush;
        *device = &dev->device.common;
        return 0;
    }

    ret = pthread_create(&dev->reader, NULL, reader_thread, dev);
    if (ret) {
        dev->vendor->common.close(&dev->vendor->common);
        free(dev);
        return -ret;
    }

    *device = &dev->device.common;
    return 0;
}

static struct hw_module_methods_t dsps_methods = {
    .open = dsps_open,
};

struct sensors_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = SENSORS_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = SENSORS_HARDWARE_MODULE_ID,
        .name = "Sensors of the DSPS",
        .author = "The LineageOS Project",
        .methods = &dsps_methods,
    },
    .get_sensors_list = dsps_get_sensors_list,
};
