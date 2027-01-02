/*
 * Copyright (C) 2027 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The sound of the circuit switched calls of the MDM9615.
 *
 * The modem processes these calls itself and exchanges their sound with the
 * codec over the SLIMbus, next to the applications processor. Its core sound
 * driver (CSD) takes the commands for that over QMI. The vendor has
 * libcsd-client.so for it, with text relocations the linker no longer loads:
 * this sends the same messages, encoded by hand, through the vendor QCCI
 * library (over qmuxd).
 */

#define LOG_TAG "csd_voice"

#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <log/log.h>
#include <tinyhal/modem_voice.h>

/* QCCI ABI */
typedef void *qmi_client_type;
typedef struct {
    uint8_t info[20];
} qmi_service_info;
typedef struct {
    uint32_t library_version;
    uint32_t idl_version;
    uint32_t service_id;
    uint32_t max_msg_len;
    uint16_t n_msgs[3];
    const void *msgs[3];
    const void *type_table;
    uint32_t idl_minor_version;
    const void *parent;
} qmi_idl_service_object;

/* The modem answers once the command is done, in some 10 ms */
#define CSD_TIMEOUT_MS 2000
#define CSD_CONNECT_TRIES 10

#define CSD_INIT 0x0021
#define CSD_OPEN_STREAM_PASSIVE 0x0023
#define CSD_OPEN_CONTEXT_FULL 0x0025
#define CSD_OPEN_MANAGER_PASSIVE 0x0026
#define CSD_OPEN_DEVICE_CONTROL 0x0027
#define CSD_DEVICE_ENABLE 0x0029
#define CSD_DEVICE_DISABLE 0x002A
#define CSD_CONTEXT_SET_DEVICE_CONFIG 0x0033
#define CSD_CONTEXT_ENABLE 0x0034
#define CSD_CONTEXT_DISABLE 0x0035
#define CSD_CONTEXT_SET_RX_VOLUME 0x0036
#define CSD_STREAM_SET_MUTE 0x003E
#define CSD_STREAM_SET_UI_PROPERTY 0x004C
#define CSD_STREAM_START_RECORD 0x004E
#define CSD_STREAM_STOP_RECORD 0x004F
#define CSD_MANAGER_ATTACH_CONTEXT 0x0055
#define CSD_MANAGER_DETACH_CONTEXT 0x0056
#define CSD_MANAGER_START 0x0057
#define CSD_MANAGER_STOP 0x0058
#define CSD_MANAGER_SET_TTY_MODE 0x005C

#define TLV_RESULT 0x02
#define TLV_HANDLE 0x11

#define CSD_RATE 48000
#define CSD_BITS 16
#define CSD_DIRECTION_RX_TX 2
#define CSD_NETWORK_ID_DEFAULT 0x00010037
#define CSD_MODULE_SLOW_TALK 0x00010EE3
#define CSD_MODULE_FENS 0x00010EEB
#define CSD_PARAM_ENABLE 0x00010E00
/* The port of the SLIMbus the modem records to, and both sides mixed on it */
#define CSD_RECORD_DEVICE 45
#define CSD_TAP_POINT_STREAM_END 0x00010F79
#define CSD_RECORD_MODE_MIXED 0x00010F7B
/* The index of the volume: 0 is the loudest */
#define CSD_VOLUME_STEPS 5

static const char session[] = "default modem voice";
#define SESSION_LEN (sizeof(session) - 1)

static struct {
    int (*get_service_list)(const qmi_idl_service_object *, qmi_service_info *, unsigned int *,
                            unsigned int *);
    int (*init)(qmi_service_info *, const qmi_idl_service_object *, void *, void *, void *,
                qmi_client_type *);
    int (*send_raw)(qmi_client_type, unsigned long, void *, int, void *, int, int *, int);
    int (*release)(qmi_client_type);
} q;

static const qmi_idl_service_object csd_service = {
    .library_version = 4,
    .idl_version = 1,
    .service_id = 0x14,
    .max_msg_len = 0x100C,
};

static qmi_client_type client;
/* The QCCI OS parameters are a few pthread objects, leave room */
static uint8_t os_params[1024] __attribute__((aligned(8)));

static uint32_t device, stream, context, manager;
static unsigned int cur_rx, cur_tx;
/* What has to be undone */
static enum { IDLE, DEVICE, CONTEXT, ATTACHED, RUNNING } state;
/* The record of the calls: wanted, and running in the modem */
static bool want_record, record_device, recording;

/* A request under construction */
struct msg {
    uint8_t buf[64];
    int len;
    int tlv;
};

static void put8(struct msg *m, uint8_t v) {
    m->buf[m->len++] = v;
}

static void put16(struct msg *m, uint16_t v) {
    put8(m, v);
    put8(m, v >> 8);
}

static void put32(struct msg *m, uint32_t v) {
    put16(m, v);
    put16(m, v >> 16);
}

static void tlv_begin(struct msg *m, uint8_t type) {
    put8(m, type);
    m->tlv = m->len;
    put16(m, 0);
}

static void tlv_end(struct msg *m) {
    int len = m->len - m->tlv - 2;

    m->buf[m->tlv] = len;
    m->buf[m->tlv + 1] = len >> 8;
}

static const uint8_t *find_tlv(const uint8_t *buf, int len, uint8_t type, int min) {
    int off = 0;

    while (off + 3 <= len) {
        int l = buf[off + 1] | (buf[off + 2] << 8);

        if (off + 3 + l > len)
            break;
        if (buf[off] == type)
            return l >= min ? buf + off + 3 : NULL;
        off += 3 + l;
    }
    return NULL;
}

/* handle: NULL, or for the one the answer gives */
static int request(unsigned long id, struct msg *m, uint32_t *handle) {
    uint8_t resp[256];
    const uint8_t *tlv;
    int len = 0, rc;

    rc = q.send_raw(client, id, m->buf, m->len, resp, sizeof(resp), &len, CSD_TIMEOUT_MS);
    if (rc) {
        ALOGE("message 0x%02lx: transport error %d", id, rc);
        return -1;
    }
    tlv = find_tlv(resp, len, TLV_RESULT, 4);
    if (!tlv || tlv[0] || tlv[1]) {
        ALOGE("message 0x%02lx: error %d", id, tlv ? tlv[2] | (tlv[3] << 8) : -1);
        return -1;
    }
    if (handle) {
        tlv = find_tlv(resp, len, TLV_HANDLE, 4);
        if (!tlv) {
            ALOGE("message 0x%02lx: no handle", id);
            return -1;
        }
        memcpy(handle, tlv, 4);
    }
    return 0;
}

/* The commands on a handle take a token, that the answer repeats */
static struct msg command(uint32_t handle) {
    struct msg m = {.len = 0};

    tlv_begin(&m, 0x01);
    put32(&m, handle);
    tlv_end(&m);
    tlv_begin(&m, 0x02);
    put32(&m, 0);
    return m;
}

static int send_command(unsigned long id, struct msg *m) {
    tlv_end(m);
    return request(id, m, NULL);
}

static int load(void) {
    void *cci;

    if (q.release)
        return 0;
    cci = dlopen("libqmi_cci.so", RTLD_NOW);
    if (!cci) {
        ALOGE("%s", dlerror());
        return -1;
    }
    q.get_service_list = dlsym(cci, "qmi_client_get_service_list");
    q.init = dlsym(cci, "qmi_client_init");
    q.send_raw = dlsym(cci, "qmi_client_send_raw_msg_sync");
    q.release = dlsym(cci, "qmi_client_release");
    if (!q.get_service_list || !q.init || !q.send_raw || !q.release) {
        ALOGE("missing QCCI symbols");
        q.release = NULL;
        return -1;
    }
    return 0;
}

static void disconnect(void) {
    if (client)
        q.release(client);
    client = NULL;
    state = IDLE;
}

static int open_handles(void) {
    struct msg m = {.len = 0};

    if (request(CSD_INIT, &m, NULL) || request(CSD_OPEN_DEVICE_CONTROL, &m, &device))
        return -1;

    tlv_begin(&m, 0x01);
    memcpy(m.buf + m.len, session, SESSION_LEN);
    m.len += SESSION_LEN;
    tlv_end(&m);
    if (request(CSD_OPEN_STREAM_PASSIVE, &m, &stream))
        return -1;

    m.len = 0;
    tlv_begin(&m, 0x01);
    put8(&m, SESSION_LEN);
    memcpy(m.buf + m.len, session, SESSION_LEN);
    m.len += SESSION_LEN;
    tlv_end(&m);
    if (request(CSD_OPEN_MANAGER_PASSIVE, &m, &manager))
        return -1;

    put32(&m, CSD_DIRECTION_RX_TX);
    put32(&m, CSD_NETWORK_ID_DEFAULT);
    tlv_end(&m);
    return request(CSD_OPEN_CONTEXT_FULL, &m, &context);
}

/* The client stays for the next calls */
static int connect_modem(void) {
    qmi_service_info info[8];
    unsigned int entries, services;
    int i, rc = -1;

    if (client)
        return 0;
    if (load())
        return -1;

    for (i = 0; i < CSD_CONNECT_TRIES; i++) {
        entries = sizeof(info) / sizeof(info[0]);
        services = 0;
        rc = q.get_service_list(&csd_service, info, &entries, &services);
        if (!rc && entries)
            break;
        usleep(20 * 1000);
    }
    if (rc || !entries) {
        ALOGE("the modem has no CSD service: %d", rc);
        return -1;
    }
    rc = q.init(&info[0], &csd_service, NULL, NULL, os_params, &client);
    if (rc) {
        ALOGE("qmi_client_init: %d", rc);
        client = NULL;
        return -1;
    }
    if (open_handles()) {
        disconnect();
        return -1;
    }
    return 0;
}

static int set_ui_property(uint32_t module, bool enable) {
    struct msg m = command(stream);

    put32(&m, module);
    put32(&m, CSD_PARAM_ENABLE);
    put16(&m, 1);
    put8(&m, enable);
    return send_command(CSD_STREAM_SET_UI_PROPERTY, &m);
}

static int start_record(void) {
    struct msg m = {.len = 0};

    tlv_begin(&m, 0x01);
    put32(&m, device);
    tlv_end(&m);
    tlv_begin(&m, 0x02);
    put8(&m, 1);
    put32(&m, CSD_RECORD_DEVICE);
    put32(&m, CSD_RATE);
    put32(&m, CSD_BITS);
    if (send_command(CSD_DEVICE_ENABLE, &m))
        return -1;
    record_device = true;

    m = command(stream);
    tlv_end(&m);
    tlv_begin(&m, 0x03);
    put32(&m, CSD_TAP_POINT_STREAM_END);
    tlv_end(&m);
    tlv_begin(&m, 0x04);
    put32(&m, CSD_TAP_POINT_STREAM_END);
    tlv_end(&m);
    tlv_begin(&m, 0x10);
    put32(&m, CSD_RECORD_DEVICE);
    tlv_end(&m);
    tlv_begin(&m, 0x11);
    put32(&m, CSD_RECORD_MODE_MIXED);
    if (send_command(CSD_STREAM_START_RECORD, &m))
        return -1;
    recording = true;
    return 0;
}

static void stop_record(void) {
    struct msg m;

    if (recording) {
        m = command(stream);
        send_command(CSD_STREAM_STOP_RECORD, &m);
        recording = false;
    }
    if (record_device) {
        m.len = 0;
        tlv_begin(&m, 0x01);
        put32(&m, device);
        tlv_end(&m);
        tlv_begin(&m, 0x02);
        put8(&m, 1);
        put32(&m, CSD_RECORD_DEVICE);
        send_command(CSD_DEVICE_DISABLE, &m);
        record_device = false;
    }
}

static int start_session(unsigned int rx, unsigned int tx) {
    struct msg m = {.len = 0};

    tlv_begin(&m, 0x01);
    put32(&m, device);
    tlv_end(&m);
    tlv_begin(&m, 0x02);
    put8(&m, 2);
    put32(&m, rx);
    put32(&m, CSD_RATE);
    put32(&m, CSD_BITS);
    put32(&m, tx);
    put32(&m, CSD_RATE);
    put32(&m, CSD_BITS);
    if (send_command(CSD_DEVICE_ENABLE, &m))
        return -1;
    cur_rx = rx;
    cur_tx = tx;
    state = DEVICE;

    m = command(context);
    put32(&m, tx);
    put32(&m, rx);
    put32(&m, CSD_RATE);
    put32(&m, CSD_RATE);
    if (send_command(CSD_CONTEXT_SET_DEVICE_CONFIG, &m))
        return -1;

    m = command(context);
    if (send_command(CSD_CONTEXT_ENABLE, &m))
        return -1;
    state = CONTEXT;

    m = command(manager);
    put32(&m, context);
    if (send_command(CSD_MANAGER_ATTACH_CONTEXT, &m))
        return -1;
    state = ATTACHED;

    m = command(manager);
    put32(&m, 0);
    if (send_command(CSD_MANAGER_SET_TTY_MODE, &m))
        return -1;

    /* The modem does without these */
    set_ui_property(CSD_MODULE_SLOW_TALK, false);
    set_ui_property(CSD_MODULE_FENS, false);

    m = command(manager);
    if (send_command(CSD_MANAGER_START, &m))
        return -1;
    state = RUNNING;
    return 0;
}

static void csd_stop(void) {
    struct msg m;
    int err = 0;

    stop_record();
    if (state >= RUNNING) {
        m = command(manager);
        err |= send_command(CSD_MANAGER_STOP, &m);
    }
    if (!err && state >= ATTACHED) {
        m = command(manager);
        put32(&m, context);
        err |= send_command(CSD_MANAGER_DETACH_CONTEXT, &m);
    }
    if (!err && state >= CONTEXT) {
        m = command(context);
        err |= send_command(CSD_CONTEXT_DISABLE, &m);
    }
    if (!err && state >= DEVICE) {
        m.len = 0;
        tlv_begin(&m, 0x01);
        put32(&m, device);
        tlv_end(&m);
        tlv_begin(&m, 0x02);
        put8(&m, 2);
        put32(&m, cur_rx);
        put32(&m, cur_tx);
        err |= send_command(CSD_DEVICE_DISABLE, &m);
    }
    state = IDLE;
    /* Start over with the next call */
    if (err)
        disconnect();
}

static int csd_start(unsigned int rx, unsigned int tx) {
    bool again = client != NULL;

    if (state != IDLE)
        csd_stop();
    for (;;) {
        if (connect_modem())
            return -1;
        if (!start_session(rx, tx))
            break;
        csd_stop();
        disconnect();
        /* The modem may have restarted since the last call */
        if (!again)
            return -1;
        again = false;
    }
    ALOGI("started on devices %u,%u", rx, tx);
    /* The call moved to other devices while it was recorded */
    if (want_record && start_record())
        stop_record();
    return 0;
}

static int csd_set_volume(float volume) {
    struct msg m;
    int index;

    if (state != RUNNING)
        return -1;
    if (volume < 0.0f)
        volume = 0.0f;
    if (volume > 1.0f)
        volume = 1.0f;
    index = CSD_VOLUME_STEPS - (int)(volume * CSD_VOLUME_STEPS + 0.5f);
    m = command(context);
    put32(&m, index);
    return send_command(CSD_CONTEXT_SET_RX_VOLUME, &m);
}

static int csd_set_mic_mute(bool mute) {
    struct msg m;

    if (state != RUNNING)
        return -1;
    m = command(stream);
    /* 0 is the direction to the network */
    put32(&m, 0);
    put32(&m, mute);
    return send_command(CSD_STREAM_SET_MUTE, &m);
}

static int csd_set_record(bool record) {
    want_record = record;
    if (!record) {
        stop_record();
        return 0;
    }
    if (state != RUNNING)
        return -1;
    if (recording)
        return 0;
    if (start_record()) {
        stop_record();
        return -1;
    }
    ALOGI("recording");
    return 0;
}

__attribute__((visibility("default"))) const struct modem_voice_ops modem_voice_ops = {
    .start = csd_start,
    .stop = csd_stop,
    .set_volume = csd_set_volume,
    .set_mic_mute = csd_set_mic_mute,
    .set_record = csd_set_record,
};
