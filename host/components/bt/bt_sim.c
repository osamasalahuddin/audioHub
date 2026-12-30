/* bt_sim.c - the ESP32's Bluetooth controller and Bluedroid, faked at the API,
 * together with the phone at the other end of the radio link.
 *
 * The phone is a puppet: "bt.*" commands on the control channel make it connect,
 * play, change tracks and so on. It answers what a real phone would answer by
 * itself (capabilities, metadata, notifications). For everything else there is
 * "bt.raw", which hands the app any callback event with any contents.
 *
 * Every call the app makes into the API is reported as a "bt.call" event. All
 * callbacks run in the BTC_TASK, as they do on the chip. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/interrupts.h"
#include "sim_hw.h"

static const char *TAG = "bt_sim";

#define SBC_SAMPLES     128     /* per frame and channel: 16 blocks of 8 subbands */
#define MAX_FRAMES      15      /* Bluedroid's PCM buffer */
#define RX_QUEUE        25      /* packets Bluedroid buffers before it drops */

/* ---- the app's side ---- */

static sim_worker_t *s_btc;
static esp_bt_controller_status_t s_ctrl = ESP_BT_CONTROLLER_STATUS_IDLE;
static esp_bluedroid_status_t s_host = ESP_BLUEDROID_STATUS_UNINITIALIZED;
static esp_a2d_cb_t s_a2d_cb;
static esp_a2d_sink_data_cb_t s_data_cb;
static esp_avrc_ct_cb_t s_ct_cb;
static esp_avrc_tg_cb_t s_tg_cb;
static esp_bt_gap_cb_t s_gap_cb;
static esp_bt_dev_cb_t s_dev_cb;
static bool s_a2d_up, s_ct_up, s_tg_up;
static esp_avrc_rn_evt_cap_mask_t s_tg_evts;
static uint16_t s_delay = 1200;
static esp_bt_pin_type_t s_pin_type = ESP_BT_PIN_TYPE_VARIABLE;
static char s_pin[17];
static volatile int s_ssp_reply, s_pin_reply;      /* -1 = waiting */
static const uint8_t s_own_addr[6] = {0x24, 0x0a, 0xc4, 0x00, 0x00, 0x02};

/* ---- the phone ---- */

static struct {
    esp_bd_addr_t bda;
    char name[64];
    bool connected, avrc, bonded, streaming;
    bool delay_report;
    int rate, channels, bitpool;
    char meta[7][256];              /* title, artist, album, track, tracks, genre, playing time */
    int volume;
    int playback;                   /* esp_avrc_playback_stat_t */
    uint32_t position;
    uint16_t caps;                  /* notifications it supports */
    uint16_t registered;            /* notifications the app is waiting for */
    uint16_t tg_features;
    char art_handle[8];
    char art_file[256];
    int art_size;
    bool art_connected;
} s_phone = {
    .bda = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01}, .name = "Simulated Phone",
    .delay_report = true, .rate = 44100, .channels = 2, .bitpool = 53,
    .meta = {"Test Tone", "audioHub Simulator", "Host Build", "1", "1", "Test", "180000"},
    .volume = 64, .playback = ESP_AVRC_PLAYBACK_STOPPED,
    .caps = 1 << ESP_AVRC_RN_PLAY_STATUS_CHANGE | 1 << ESP_AVRC_RN_TRACK_CHANGE | 1 << ESP_AVRC_RN_PLAY_POS_CHANGED,
    .tg_features = ESP_AVRC_FEAT_FLAG_CAT1,
    .art_handle = "1000748", .art_size = 14118,
};
static const char *const META_KEYS[7] = {"title", "artist", "album", "track", "tracks", "genre", "duration_ms"};

/* The radio. Written by the control thread, read by the engine; plain words. */
static volatile struct { int frames; double loss; double jitter_ms; } s_link = {.frames = 5};
static volatile bool s_stream_on;
static volatile int s_due;              /* packets that have arrived and wait for the BTC task */
static double s_next_pkt, s_nominal;
static unsigned s_seed = 1;

/* ---- helpers ---- */

/* Report an API call. Arguments: pairs of name and number, NULL terminated. */
static void called(const char *fn, ...)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "fn", fn);
    va_list ap;
    va_start(ap, fn);
    const char *k;
    while ((k = va_arg(ap, const char *)) != NULL) {
        cJSON_AddNumberToObject(o, k, va_arg(ap, int));
    }
    va_end(ap);
    sim_ctl_event("bt.call", o);
}

static void bda_text(const uint8_t *b, char *out)
{
    sprintf(out, "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]);
}

static bool parse_bda(const char *s, uint8_t *b)
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        b[i] = v[i];
    }
    return true;
}

/* Over the air, events do not arrive in the same instant. The app's work queue
 * holds only ten of them, so this matters. */
static void gap(void)
{
    vTaskDelay(1);
}

static void a2d(esp_a2d_cb_event_t e, esp_a2d_cb_param_t *p)
{
    if (s_a2d_cb) {
        s_a2d_cb(e, p);
    }
}

static void ct(esp_avrc_ct_cb_event_t e, esp_avrc_ct_cb_param_t *p)
{
    if (s_ct_cb && s_ct_up) {
        s_ct_cb(e, p);
    }
}

static void tg(esp_avrc_tg_cb_event_t e, esp_avrc_tg_cb_param_t *p)
{
    if (s_tg_cb && s_tg_up) {
        s_tg_cb(e, p);
    }
}

static void gapcb(esp_bt_gap_cb_event_t e, esp_bt_gap_cb_param_t *p)
{
    if (s_gap_cb) {
        s_gap_cb(e, p);
    }
}

/* ---- audio ---- */

static int packet_bytes(void)
{
    return s_link.frames * SBC_SAMPLES * 2 * s_phone.channels;
}

static uint32_t pcm_queued(void)
{
    return sim_ring_used(&g_pool->ring[SIM_RING_BT_PCM]) + sim_ring_used(&g_pool->ring[SIM_RING_BT_PCMNET]);
}

static void deliver_packet(void *arg)
{
    static uint8_t pcm[MAX_FRAMES * SBC_SAMPLES * 4];
    __atomic_sub_fetch(&s_due, 1, __ATOMIC_ACQ_REL);
    if (!s_phone.streaming) {
        return;
    }
    uint32_t want = packet_bytes();
    /* Take a whole packet from one source: mixing them would tear samples. */
    sim_ring_t *r = &g_pool->ring[SIM_RING_BT_PCM];
    if (sim_ring_used(r) < want) {
        r = &g_pool->ring[SIM_RING_BT_PCMNET];
    }
    if (sim_ring_used(r) < want) {
        g_pool->bt.underruns++;         /* the phone has nothing to say */
        return;
    }
    sim_ring_pull(r, pcm, want);
    if (s_link.loss > 0 && rand_r(&s_seed) < s_link.loss / 100.0 * RAND_MAX) {
        g_pool->bt.packets_lost++;
        return;
    }
    g_pool->bt.packets++;
    g_pool->bt.pcm_bytes += want;
    if (s_data_cb) {
        s_data_cb(pcm, want);
    }
}

/* Engine thread: decides when packets arrive. */
void sim_bt_step(uint64_t now_ns, bool *busy)
{
    if (!s_stream_on) {
        s_nominal = 0;
        return;
    }
    *busy = true;
    double now = (double)now_ns;
    double period = 1e9 * s_link.frames * SBC_SAMPLES / s_phone.rate;
    if (s_nominal == 0 || now - s_nominal > 1e9) {
        s_nominal = s_next_pkt = now + period;
    }
    while (s_next_pkt <= now) {
        if (__atomic_load_n(&s_due, __ATOMIC_ACQUIRE) >= RX_QUEUE) {
            g_pool->bt.packets_lost++;
        } else {
            __atomic_add_fetch(&s_due, 1, __ATOMIC_ACQ_REL);
            sim_worker_post(s_btc, deliver_packet, NULL);
        }
        /* Jitter delays a packet; later ones queue up behind it, as retransmissions do. */
        s_nominal += period;
        double late = s_link.jitter_ms * 1e6 * rand_r(&s_seed) / RAND_MAX;
        double arrival = s_nominal + late;
        s_next_pkt = arrival > s_next_pkt ? arrival : s_next_pkt;
    }
}

static void set_streaming(bool on)
{
    if (on == s_phone.streaming) {
        return;
    }
    s_phone.streaming = on;
    g_pool->bt.streaming = on;
    esp_a2d_cb_param_t p = {0};
    memcpy(p.audio_stat.remote_bda, s_phone.bda, 6);
    p.audio_stat.state = on ? ESP_A2D_AUDIO_STATE_STARTED : ESP_A2D_AUDIO_STATE_SUSPEND;
    if (!on) {
        s_stream_on = false;
    }
    a2d(ESP_A2D_AUDIO_STATE_EVT, &p);
    if (on) {
        gap();
        s_stream_on = true;
        sim_engine_kick();
    }
}

static void send_codec(void)
{
    esp_a2d_cb_param_t p = {0};
    memcpy(p.audio_cfg.remote_bda, s_phone.bda, 6);
    p.audio_cfg.mcc.type = ESP_A2D_MCT_SBC;
    uint8_t *sbc = p.audio_cfg.mcc.cie.sbc;     /* A2DP spec, 4.3.2 */
    sbc[0] = s_phone.rate == 16000 ? 0x80 : s_phone.rate == 32000 ? 0x40 : s_phone.rate == 44100 ? 0x20 : 0x10;
    sbc[0] |= s_phone.channels == 1 ? 0x08 : 0x01;      /* mono or joint stereo */
    sbc[1] = 0x15;                                      /* 16 blocks, 8 subbands, loudness */
    sbc[2] = 2;
    sbc[3] = s_phone.bitpool;
    g_pool->bt.sample_rate = s_phone.rate;
    g_pool->bt.channels = s_phone.channels;
    a2d(ESP_A2D_AUDIO_CFG_EVT, &p);
}

/* ---- connection ---- */

static void conn_event(esp_a2d_connection_state_t st, bool abnormal)
{
    esp_a2d_cb_param_t p = {0};
    p.conn_stat.state = st;
    p.conn_stat.disc_rsn = abnormal ? ESP_A2D_DISC_RSN_ABNORMAL : ESP_A2D_DISC_RSN_NORMAL;
    memcpy(p.conn_stat.remote_bda, s_phone.bda, 6);
    a2d(ESP_A2D_CONNECTION_STATE_EVT, &p);
}

static void acl_down(int reason)
{
    esp_bt_gap_cb_param_t g = {0};
    g.acl_disconn_cmpl_stat.reason = reason;
    g.acl_disconn_cmpl_stat.handle = 0x80;
    memcpy(g.acl_disconn_cmpl_stat.bda, s_phone.bda, 6);
    gapcb(ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT, &g);
}

static bool wait_reply(volatile int *reply)
{
    for (int i = 0; i < 30 * configTICK_RATE_HZ && *reply < 0; i++) {
        vTaskDelay(1);      /* the app may answer from another task */
    }
    return *reply == 1;
}

/* Returns an error text, or NULL. */
static const char *pair(const cJSON *m)
{
    esp_bt_gap_cb_param_t g = {0};
    bool ok;
    if (sim_json_bool(m, "ssp", true)) {
        s_ssp_reply = -1;
        memcpy(g.cfm_req.bda, s_phone.bda, 6);
        g.cfm_req.num_val = (uint32_t)sim_json_num(m, "passkey", 123456);
        gapcb(ESP_BT_GAP_CFM_REQ_EVT, &g);
        ok = wait_reply(&s_ssp_reply);
    } else {
        if (s_pin_type == ESP_BT_PIN_TYPE_VARIABLE) {
            s_pin_reply = -1;
            memcpy(g.pin_req.bda, s_phone.bda, 6);
            gapcb(ESP_BT_GAP_PIN_REQ_EVT, &g);
            ok = wait_reply(&s_pin_reply);
        } else {
            ok = true;
        }
        ok = ok && !strcmp(sim_json_str(m, "pin", s_pin), s_pin);
    }
    gap();
    memset(&g, 0, sizeof(g));
    memcpy(g.auth_cmpl.bda, s_phone.bda, 6);
    g.auth_cmpl.stat = ok ? ESP_BT_STATUS_SUCCESS : ESP_BT_STATUS_AUTH_FAILURE;
    g.auth_cmpl.lk_type = ESP_BT_LINK_KEY_AUTHED_COMB_P256;
    strlcpy((char *)g.auth_cmpl.device_name, s_phone.name, sizeof(g.auth_cmpl.device_name));
    gapcb(ESP_BT_GAP_AUTH_CMPL_EVT, &g);
    s_phone.bonded = ok;
    return ok ? NULL : "pairing failed";
}

static void register_volume(void)
{
    if (s_tg_evts.bits & (1 << ESP_AVRC_RN_VOLUME_CHANGE)) {
        esp_avrc_tg_cb_param_t t = {0};
        t.reg_ntf.event_id = ESP_AVRC_RN_VOLUME_CHANGE;
        tg(ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT, &t);
    }
}

static const char *do_connect(const cJSON *m)
{
    if (!s_a2d_up) {
        return "the app has not initialised the A2DP sink yet";
    }
    if (s_phone.connected) {
        return "already connected";
    }
    if (!g_pool->bt.connectable && !sim_json_bool(m, "force", false)) {
        return "the app is not connectable at the moment";
    }
    uint8_t old[6];
    memcpy(old, s_phone.bda, 6);
    const char *a = sim_json_str(m, "bda", NULL);
    if (a && !parse_bda(a, s_phone.bda)) {
        memcpy(s_phone.bda, old, 6);
        return "bda must look like aa:bb:cc:dd:ee:ff";
    }
    if (memcmp(old, s_phone.bda, 6)) {
        s_phone.bonded = false;         /* a different phone */
    }
    s_phone.bonded = sim_json_bool(m, "bonded", s_phone.bonded);
    strlcpy(s_phone.name, sim_json_str(m, "name", s_phone.name), sizeof(s_phone.name));

    esp_bt_gap_cb_param_t g = {0};
    g.acl_conn_cmpl_stat.stat = ESP_BT_STATUS_SUCCESS;
    g.acl_conn_cmpl_stat.handle = 0x80;
    memcpy(g.acl_conn_cmpl_stat.bda, s_phone.bda, 6);
    gapcb(ESP_BT_GAP_ACL_CONN_CMPL_STAT_EVT, &g);
    gap();
    if (!s_phone.bonded) {
        const char *err = pair(m);
        if (err) {
            gap();
            acl_down(ESP_BT_STATUS_HCI_AUTH_FAILURE);
            return err;
        }
        gap();
    }
    memset(&g, 0, sizeof(g));
    memcpy(g.enc_chg.bda, s_phone.bda, 6);
    g.enc_chg.enc_mode = ESP_BT_ENC_MODE_E0;
    gapcb(ESP_BT_GAP_ENC_CHG_EVT, &g);

    conn_event(ESP_A2D_CONNECTION_STATE_CONNECTING, false);
    gap();
    send_codec();                       /* Bluedroid reports the codec before the connection */
    gap();
    esp_a2d_cb_param_t p = {0};
    p.a2d_psc_cfg_stat.psc_mask = s_phone.delay_report ? ESP_A2D_PSC_DELAY_RPT : 0;
    a2d(ESP_A2D_SNK_PSC_CFG_EVT, &p);
    gap();
    s_phone.connected = true;
    g_pool->bt.connected = 1;
    conn_event(ESP_A2D_CONNECTION_STATE_CONNECTED, false);
    if (!sim_json_bool(m, "avrcp", true)) {
        return NULL;
    }

    s_phone.avrc = true;
    s_phone.registered = 0;
    gap();
    esp_avrc_ct_cb_param_t c = {0};
    c.conn_stat.connected = true;
    memcpy(c.conn_stat.remote_bda, s_phone.bda, 6);
    ct(ESP_AVRC_CT_CONNECTION_STATE_EVT, &c);
    esp_avrc_tg_cb_param_t t = {0};
    t.conn_stat.connected = true;
    memcpy(t.conn_stat.remote_bda, s_phone.bda, 6);
    tg(ESP_AVRC_TG_CONNECTION_STATE_EVT, &t);
    gap();
    memset(&c, 0, sizeof(c));
    c.rmt_feats.feat_mask = ESP_AVRC_FEAT_RCTG | ESP_AVRC_FEAT_RCCT | ESP_AVRC_FEAT_META_DATA | ESP_AVRC_FEAT_ADV_CTRL;
    c.rmt_feats.tg_feat_flag = s_phone.tg_features;
    memcpy(c.rmt_feats.remote_bda, s_phone.bda, 6);
    ct(ESP_AVRC_CT_REMOTE_FEATURES_EVT, &c);
    memset(&t, 0, sizeof(t));
    t.rmt_feats.feat_mask = ESP_AVRC_FEAT_RCTG | ESP_AVRC_FEAT_RCCT | ESP_AVRC_FEAT_META_DATA | ESP_AVRC_FEAT_ADV_CTRL;
    t.rmt_feats.ct_feat_flag = ESP_AVRC_FEAT_FLAG_CAT2;
    memcpy(t.rmt_feats.remote_bda, s_phone.bda, 6);
    tg(ESP_AVRC_TG_REMOTE_FEATURES_EVT, &t);
    gap();
    register_volume();
    return NULL;
}

static const char *do_disconnect(bool abnormal)
{
    if (!s_phone.connected) {
        return "not connected";
    }
    set_streaming(false);
    if (s_phone.art_connected) {
        s_phone.art_connected = false;
        esp_avrc_ct_cb_param_t c = {0};
        c.cover_art_state.state = ESP_AVRC_COVER_ART_DISCONNECTED;
        ct(ESP_AVRC_CT_COVER_ART_STATE_EVT, &c);
        gap();
    }
    if (s_phone.avrc) {
        s_phone.avrc = false;
        esp_avrc_ct_cb_param_t c = {0};
        memcpy(c.conn_stat.remote_bda, s_phone.bda, 6);
        ct(ESP_AVRC_CT_CONNECTION_STATE_EVT, &c);
        esp_avrc_tg_cb_param_t t = {0};
        memcpy(t.conn_stat.remote_bda, s_phone.bda, 6);
        tg(ESP_AVRC_TG_CONNECTION_STATE_EVT, &t);
        gap();
    }
    if (!abnormal) {                    /* a phone that walks away does not say goodbye */
        conn_event(ESP_A2D_CONNECTION_STATE_DISCONNECTING, false);
        gap();
    }
    s_phone.connected = false;
    g_pool->bt.connected = 0;
    conn_event(ESP_A2D_CONNECTION_STATE_DISCONNECTED, abnormal);
    acl_down(abnormal ? ESP_BT_STATUS_HCI_CONNECTION_TOUT : ESP_BT_STATUS_HCI_PEER_USER);
    return NULL;
}

/* ---- AVRCP ---- */

static void notify(int event)
{
    if (!s_phone.avrc || !(s_phone.registered & (1 << event))) {
        return;                         /* one registration buys one notification */
    }
    s_phone.registered &= ~(1 << event);
    esp_avrc_ct_cb_param_t c = {0};
    c.change_ntf.event_id = event;
    if (event == ESP_AVRC_RN_PLAY_STATUS_CHANGE) {
        c.change_ntf.event_parameter.playback = s_phone.playback;
    } else if (event == ESP_AVRC_RN_PLAY_POS_CHANGED) {
        c.change_ntf.event_parameter.play_pos = s_phone.position;
    }
    ct(ESP_AVRC_CT_CHANGE_NOTIFY_EVT, &c);
}

static void set_playback(int st)
{
    if (st != s_phone.playback) {
        s_phone.playback = st;
        notify(ESP_AVRC_RN_PLAY_STATUS_CHANGE);
    }
}

static void job_caps(void *arg)
{
    esp_avrc_ct_cb_param_t c = {0};
    c.get_rn_caps_rsp.cap_count = __builtin_popcount(s_phone.caps);
    c.get_rn_caps_rsp.evt_set.bits = s_phone.caps;
    gap();
    ct(ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT, &c);
}

static void job_metadata(void *arg)
{
    int mask = (int)(intptr_t)arg;
    for (int i = 0; i < 8; i++) {
        const char *text = i < 7 ? s_phone.meta[i] : s_phone.art_handle;
        if (!(mask & (1 << i)) || !*text) {
            continue;
        }
        gap();
        esp_avrc_ct_cb_param_t c = {0};
        c.meta_rsp.attr_id = 1 << i;
        c.meta_rsp.attr_text = (uint8_t *)text;
        c.meta_rsp.attr_length = strlen(text);
        ct(ESP_AVRC_CT_METADATA_RSP_EVT, &c);
    }
}

static void job_play_status(void *arg)
{
    esp_avrc_ct_cb_param_t c = {0};
    c.play_status_rsp.song_length = strtoul(s_phone.meta[6], NULL, 10);
    c.play_status_rsp.song_position = s_phone.position;
    c.play_status_rsp.play_status = s_phone.playback;
    gap();
    ct(ESP_AVRC_CT_PLAY_STATUS_RSP_EVT, &c);
}

static void job_passthrough(void *arg)
{
    uint32_t v = (uint32_t)(uintptr_t)arg;
    esp_avrc_ct_cb_param_t c = {0};
    c.psth_rsp.tl = v >> 16;
    c.psth_rsp.key_code = v >> 8;
    c.psth_rsp.key_state = v;
    c.psth_rsp.rsp_code = ESP_AVRC_RSP_ACCEPT;
    gap();
    ct(ESP_AVRC_CT_PASSTHROUGH_RSP_EVT, &c);
}

static void job_volume_rsp(void *arg)
{
    esp_avrc_ct_cb_param_t c = {0};
    c.set_volume_rsp.volume = s_phone.volume = (int)(intptr_t)arg;
    gap();
    ct(ESP_AVRC_CT_SET_ABSOLUTE_VOLUME_RSP_EVT, &c);
}

static void job_art_connect(void *arg)
{
    esp_avrc_ct_cb_param_t c = {0};
    s_phone.art_connected = arg != NULL;
    c.cover_art_state.state = arg ? ESP_AVRC_COVER_ART_CONNECTED : ESP_AVRC_COVER_ART_DISCONNECTED;
    gap();
    ct(ESP_AVRC_CT_COVER_ART_STATE_EVT, &c);
}

static void job_art_get(void *arg)
{
    static uint8_t chunk[900];
    sim_sig_t s;
    FILE *f = NULL;
    int left = s_phone.art_size;
    if (*s_phone.art_file) {
        sim_sig_block(&s);
        f = fopen(s_phone.art_file, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            left = ftell(f);
            rewind(f);
        }
        sim_sig_restore(&s);
    }
    bool ok = left > 0 && (f || !*s_phone.art_file);
    do {
        int n = !ok ? 0 : left < (int)sizeof(chunk) ? left : (int)sizeof(chunk);
        if (f) {
            sim_sig_block(&s);
            n = fread(chunk, 1, n, f);
            sim_sig_restore(&s);
        } else {
            memset(chunk, 0x55, n);
        }
        left = n > 0 ? left - n : 0;
        esp_avrc_ct_cb_param_t c = {0};
        c.cover_art_data.status = ok ? ESP_BT_STATUS_SUCCESS : ESP_BT_STATUS_FAIL;
        c.cover_art_data.final = left == 0;
        c.cover_art_data.data_len = n;
        c.cover_art_data.p_data = chunk;
        gap();
        ct(ESP_AVRC_CT_COVER_ART_DATA_EVT, &c);
    } while (left > 0 && s_phone.art_connected);
    if (f) {
        sim_sig_block(&s);
        fclose(f);
        sim_sig_restore(&s);
    }
}

/* ---- commands from outside; these run in the BTC task ---- */

static const char *cmd_config(const cJSON *m)
{
    int rate = (int)sim_json_num(m, "rate", s_phone.rate);
    int ch = (int)sim_json_num(m, "channels", s_phone.channels);
    if (rate != 16000 && rate != 32000 && rate != 44100 && rate != 48000) {
        return "SBC rates are 16000, 32000, 44100 and 48000";
    }
    if (ch != 1 && ch != 2) {
        return "channels must be 1 or 2";
    }
    bool changed = rate != s_phone.rate || ch != s_phone.channels;
    bool was = s_phone.streaming;
    if (changed && was) {
        set_streaming(false);           /* a phone can only reconfigure a stopped stream */
        gap();
    }
    s_phone.rate = rate;
    s_phone.channels = ch;
    s_phone.bitpool = (int)sim_json_num(m, "bitpool", s_phone.bitpool);
    s_phone.delay_report = sim_json_bool(m, "delay_report", s_phone.delay_report);
    s_phone.caps = (uint16_t)sim_json_num(m, "notifications", s_phone.caps);
    s_phone.tg_features = (uint16_t)sim_json_num(m, "features", s_phone.tg_features);
    if (cJSON_HasObjectItem(m, "cover_art")) {
        bool on = sim_json_bool(m, "cover_art", false);
        s_phone.tg_features = on ? s_phone.tg_features | ESP_AVRC_FEAT_FLAG_TG_COVER_ART
                              : s_phone.tg_features & ~ESP_AVRC_FEAT_FLAG_TG_COVER_ART;
    }
    s_phone.art_size = (int)sim_json_num(m, "cover_art_size", s_phone.art_size);
    strlcpy(s_phone.art_file, sim_json_str(m, "cover_art_file", s_phone.art_file), sizeof(s_phone.art_file));
    if (changed && s_phone.connected) {
        send_codec();
        if (was) {
            gap();
            set_streaming(true);
        }
    }
    return NULL;
}

static const char *cmd_link(const cJSON *m)
{
    int frames = (int)sim_json_num(m, "frames_per_packet", s_link.frames);
    double loss = sim_json_num(m, "loss_pct", s_link.loss), jitter = sim_json_num(m, "jitter_ms", s_link.jitter_ms);
    if (frames < 1 || frames > MAX_FRAMES || loss < 0 || loss > 100 || jitter < 0) {
        return "frames_per_packet is 1 to 15, loss_pct 0 to 100, jitter_ms 0 or more";
    }
    s_link.frames = frames;
    s_link.loss = loss;
    s_link.jitter_ms = jitter;
    return NULL;
}

static const char *cmd_metadata(const cJSON *m)
{
    for (int i = 0; i < 7; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(m, META_KEYS[i]);
        if (cJSON_IsString(v)) {
            strlcpy(s_phone.meta[i], v->valuestring, sizeof(s_phone.meta[i]));
        } else if (cJSON_IsNumber(v)) {
            snprintf(s_phone.meta[i], sizeof(s_phone.meta[i]), "%.0f", v->valuedouble);
        }
    }
    const char *h = sim_json_str(m, "cover_art_handle", NULL);
    if (h) {
        strlcpy(s_phone.art_handle, h, sizeof(s_phone.art_handle));
    }
    s_phone.position = 0;
    notify(ESP_AVRC_RN_TRACK_CHANGE);
    return NULL;
}

static const char *cmd_raw(const cJSON *m)
{
    const char *api = sim_json_str(m, "api", ""), *hex = sim_json_str(m, "hex", "");
    int event = (int)sim_json_num(m, "event", 0);
    union {
        esp_a2d_cb_param_t a2d;
        esp_avrc_ct_cb_param_t ct;
        esp_avrc_tg_cb_param_t tg;
        esp_bt_gap_cb_param_t gap;
        uint8_t bytes[1024];
    } p = {0};
    size_t n = strlen(hex) / 2;
    if (n > sizeof(p)) {
        return "too many bytes";
    }
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) {
            return "bad hex";
        }
        p.bytes[i] = v;
    }
    if (!strcmp(api, "a2d")) {
        a2d(event, &p.a2d);
    } else if (!strcmp(api, "avrc_ct")) {
        ct(event, &p.ct);
    } else if (!strcmp(api, "avrc_tg")) {
        tg(event, &p.tg);
    } else if (!strcmp(api, "gap")) {
        gapcb(event, &p.gap);
    } else {
        return "api must be a2d, avrc_ct, avrc_tg or gap";
    }
    return NULL;
}

static const char *cmd_playback(const cJSON *m)
{
    static const char *const names[] = {"stopped", "playing", "paused", "fwd_seek", "rev_seek"};
    const char *st = sim_json_str(m, "state", "");
    for (int i = 0; i < 5; i++) {
        if (!strcmp(st, names[i])) {
            set_playback(i);
            return NULL;
        }
    }
    return "state must be stopped, playing, paused, fwd_seek or rev_seek";
}

static void job_command(void *arg)
{
    sim_req_t *req = arg;
    const cJSON *m = req->msg;
    const char *cmd = sim_json_str(m, "cmd", "") + 3, *err = NULL;
    if (!strcmp(cmd, "connect")) {
        err = do_connect(m);
    } else if (!strcmp(cmd, "disconnect")) {
        err = do_disconnect(sim_json_bool(m, "abnormal", false));
    } else if (!strcmp(cmd, "start") || !strcmp(cmd, "suspend")) {
        if (!s_phone.connected) {
            err = "not connected";
        } else {
            set_streaming(cmd[1] == 't');
            set_playback(cmd[1] == 't' ? ESP_AVRC_PLAYBACK_PLAYING : ESP_AVRC_PLAYBACK_PAUSED);
        }
    } else if (!strcmp(cmd, "config")) {
        err = cmd_config(m);
    } else if (!strcmp(cmd, "link")) {
        err = cmd_link(m);
    } else if (!strcmp(cmd, "metadata")) {
        err = cmd_metadata(m);
    } else if (!strcmp(cmd, "playback")) {
        err = cmd_playback(m);
    } else if (!strcmp(cmd, "position")) {
        s_phone.position = (uint32_t)sim_json_num(m, "ms", 0);
        notify(ESP_AVRC_RN_PLAY_POS_CHANGED);
    } else if (!strcmp(cmd, "volume")) {
        int v = (int)sim_json_num(m, "volume", -1);
        if (!s_phone.avrc) {
            err = "AVRCP is not connected";
        } else if (v < 0 || v > 127) {
            err = "volume is 0 to 127";
        } else {
            esp_avrc_tg_cb_param_t t = {0};
            t.set_abs_vol.volume = s_phone.volume = v;
            tg(ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT, &t);
        }
    } else if (!strcmp(cmd, "key")) {
        esp_avrc_tg_cb_param_t t = {0};
        int state = (int)sim_json_num(m, "state", -1);  /* default: press and release */
        t.psth_cmd.key_code = (uint8_t)sim_json_num(m, "code", ESP_AVRC_PT_CMD_PLAY);
        if (!s_phone.avrc) {
            err = "AVRCP is not connected";
        } else {
            for (int i = state < 0 ? 0 : state; i <= (state < 0 ? 1 : state); i++) {
                t.psth_cmd.key_state = i;
                tg(ESP_AVRC_TG_PASSTHROUGH_CMD_EVT, &t);
                gap();
            }
        }
    } else if (!strcmp(cmd, "raw")) {
        err = cmd_raw(m);
    } else {
        err = "unknown command";
    }
    cJSON *extra = cJSON_CreateObject();
    cJSON_AddNumberToObject(extra, "pcm_queued", pcm_queued());
    sim_ctl_reply(req, err, extra);
}

static bool on_command(sim_req_t *req)
{
    sim_worker_post(s_btc, job_command, req);
    return true;
}

/* ---- controller and host ---- */

esp_err_t esp_bt_controller_mem_release(esp_bt_mode_t mode)
{
    return s_ctrl == ESP_BT_CONTROLLER_STATUS_IDLE ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_bt_mem_release(esp_bt_mode_t mode)
{
    return esp_bt_controller_mem_release(mode);
}

esp_err_t esp_bt_controller_init(esp_bt_controller_config_t *cfg)
{
    if (s_ctrl != ESP_BT_CONTROLLER_STATUS_IDLE) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!cfg || cfg->magic != ESP_BT_CONTROLLER_CONFIG_MAGIC_VAL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_ctrl = ESP_BT_CONTROLLER_STATUS_INITED;
    called(__func__, NULL);
    return ESP_OK;
}

esp_err_t esp_bt_controller_deinit(void)
{
    if (s_ctrl != ESP_BT_CONTROLLER_STATUS_INITED) {
        return ESP_ERR_INVALID_STATE;
    }
    s_ctrl = ESP_BT_CONTROLLER_STATUS_IDLE;
    return ESP_OK;
}

esp_err_t esp_bt_controller_enable(esp_bt_mode_t mode)
{
    if (s_ctrl != ESP_BT_CONTROLLER_STATUS_INITED) {
        return ESP_ERR_INVALID_STATE;
    }
    s_ctrl = ESP_BT_CONTROLLER_STATUS_ENABLED;
    called(__func__, "mode", (int)mode, NULL);
    return ESP_OK;
}

esp_err_t esp_bt_controller_disable(void)
{
    if (s_ctrl != ESP_BT_CONTROLLER_STATUS_ENABLED) {
        return ESP_ERR_INVALID_STATE;
    }
    s_ctrl = ESP_BT_CONTROLLER_STATUS_INITED;
    return ESP_OK;
}

esp_bt_controller_status_t esp_bt_controller_get_status(void)
{
    return s_ctrl;
}

esp_err_t esp_bt_sleep_enable(void)
{
    return s_ctrl == ESP_BT_CONTROLLER_STATUS_ENABLED ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_bt_sleep_disable(void)
{
    return s_ctrl == ESP_BT_CONTROLLER_STATUS_ENABLED ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_bluedroid_status_t esp_bluedroid_get_status(void)
{
    return s_host;
}

esp_err_t esp_bluedroid_init_with_cfg(esp_bluedroid_config_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_ctrl != ESP_BT_CONTROLLER_STATUS_ENABLED || s_host != ESP_BLUEDROID_STATUS_UNINITIALIZED) {
        ESP_LOGE(TAG, "Controller not initialised, or Bluedroid already is");
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_btc) {
        s_btc = sim_worker_create("BTC_TASK", configMAX_PRIORITIES - 6, ETS_BT_BB_INTR_SOURCE);
    }
    s_host = ESP_BLUEDROID_STATUS_INITIALIZED;
    called(__func__, "ssp_en", (int)cfg->ssp_en, NULL);
    return ESP_OK;
}

esp_err_t esp_bluedroid_init(void)
{
    esp_bluedroid_config_t cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    return esp_bluedroid_init_with_cfg(&cfg);
}

esp_err_t esp_bluedroid_enable(void)
{
    if (s_host != ESP_BLUEDROID_STATUS_INITIALIZED) {
        return ESP_ERR_INVALID_STATE;
    }
    s_host = ESP_BLUEDROID_STATUS_ENABLED;
    sim_ctl_register("bt.", on_command);
    called(__func__, NULL);
    return ESP_OK;
}

esp_err_t esp_bluedroid_disable(void)
{
    if (s_host != ESP_BLUEDROID_STATUS_ENABLED) {
        return ESP_ERR_INVALID_STATE;
    }
    s_host = ESP_BLUEDROID_STATUS_INITIALIZED;
    return ESP_OK;
}

esp_err_t esp_bluedroid_deinit(void)
{
    if (s_host != ESP_BLUEDROID_STATUS_INITIALIZED) {
        return ESP_ERR_INVALID_STATE;
    }
    s_host = ESP_BLUEDROID_STATUS_UNINITIALIZED;
    return ESP_OK;
}

#define NEED_HOST() do { if (s_host != ESP_BLUEDROID_STATUS_ENABLED) return ESP_ERR_INVALID_STATE; } while (0)

/* ---- device and GAP ---- */

const uint8_t *esp_bt_dev_get_address(void)
{
    return s_host == ESP_BLUEDROID_STATUS_ENABLED ? s_own_addr : NULL;
}

esp_err_t esp_bt_dev_register_callback(esp_bt_dev_cb_t cb)
{
    NEED_HOST();
    s_dev_cb = cb;
    return ESP_OK;
}

esp_err_t esp_bt_gap_register_callback(esp_bt_gap_cb_t cb)
{
    NEED_HOST();
    s_gap_cb = cb;
    return ESP_OK;
}

esp_err_t esp_bt_gap_set_device_name(const char *name)
{
    NEED_HOST();
    if (!name || strlen(name) > ESP_BT_GAP_MAX_BDNAME_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(g_pool->bt.device_name, name, sizeof(g_pool->bt.device_name));
    called(__func__, NULL);
    return ESP_OK;
}

static void job_name(void *arg)
{
    esp_bt_dev_cb_param_t p = {.name_res = {.status = ESP_BT_STATUS_SUCCESS, .name = g_pool->bt.device_name}};
    if (s_dev_cb) {
        s_dev_cb(ESP_BT_DEV_NAME_RES_EVT, &p);
    }
    esp_bt_gap_cb_param_t g = {.get_dev_name_cmpl = {.status = ESP_BT_STATUS_SUCCESS, .name = g_pool->bt.device_name}};
    gapcb(ESP_BT_GAP_GET_DEV_NAME_CMPL_EVT, &g);
}

esp_err_t esp_bt_gap_get_device_name(void)
{
    NEED_HOST();
    sim_worker_post(s_btc, job_name, NULL);
    return ESP_OK;
}

esp_err_t esp_bt_gap_set_scan_mode(esp_bt_connection_mode_t c, esp_bt_discovery_mode_t d)
{
    NEED_HOST();
    if (c == ESP_BT_NON_CONNECTABLE && d != ESP_BT_NON_DISCOVERABLE) {
        return ESP_ERR_INVALID_ARG;
    }
    g_pool->bt.connectable = c == ESP_BT_CONNECTABLE;
    g_pool->bt.discoverable = d != ESP_BT_NON_DISCOVERABLE;
    called(__func__, "connectable", (int)c, "discoverable", (int)d, NULL);
    return ESP_OK;
}

esp_err_t esp_bt_gap_set_security_param(esp_bt_sp_param_t type, void *value, uint8_t len)
{
    NEED_HOST();
    called(__func__, "type", (int)type, "value", value && len ? *(uint8_t *)value : -1, NULL);
    return ESP_OK;
}

esp_err_t esp_bt_gap_set_pin(esp_bt_pin_type_t type, uint8_t len, esp_bt_pin_code_t pin)
{
    NEED_HOST();
    if (len > 16) {
        return ESP_ERR_INVALID_ARG;
    }
    s_pin_type = type;
    memcpy(s_pin, pin, len);
    s_pin[len] = 0;
    called(__func__, "type", (int)type, "len", len, NULL);
    return ESP_OK;
}

esp_err_t esp_bt_gap_pin_reply(esp_bd_addr_t bda, bool accept, uint8_t len, esp_bt_pin_code_t pin)
{
    NEED_HOST();
    if (len > 16) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(s_pin, pin, len);
    s_pin[len] = 0;
    s_pin_reply = accept;
    called(__func__, "accept", accept, NULL);
    return ESP_OK;
}

esp_err_t esp_bt_gap_ssp_confirm_reply(esp_bd_addr_t bda, bool accept)
{
    NEED_HOST();
    s_ssp_reply = accept;
    called(__func__, "accept", accept, NULL);
    return ESP_OK;
}

int esp_bt_gap_get_bond_device_num(void)
{
    return s_phone.bonded;
}

esp_err_t esp_bt_gap_get_bond_device_list(int *num, esp_bd_addr_t *list)
{
    NEED_HOST();
    if (!num || !list || *num < 1) {
        return ESP_ERR_INVALID_ARG;
    }
    *num = s_phone.bonded;
    if (s_phone.bonded) {
        memcpy(list[0], s_phone.bda, 6);
    }
    return ESP_OK;
}

static void job_unbond(void *arg)
{
    esp_bt_gap_cb_param_t g = {0};
    memcpy(g.remove_bond_dev_cmpl.bda, s_phone.bda, 6);
    s_phone.bonded = false;
    gapcb(ESP_BT_GAP_REMOVE_BOND_DEV_COMPLETE_EVT, &g);
}

esp_err_t esp_bt_gap_remove_bond_device(esp_bd_addr_t bda)
{
    NEED_HOST();
    if (!s_phone.bonded || memcmp(bda, s_phone.bda, 6)) {
        return ESP_FAIL;
    }
    sim_worker_post(s_btc, job_unbond, NULL);
    return ESP_OK;
}

/* ---- A2DP sink ---- */

static void job_a2d_init(void *arg)
{
    esp_a2d_cb_param_t p = {0};
    p.a2d_prof_stat.init_state = arg ? ESP_A2D_INIT_SUCCESS : ESP_A2D_DEINIT_SUCCESS;
    a2d(ESP_A2D_PROF_STATE_EVT, &p);
}

esp_err_t esp_a2d_sink_init(void)
{
    NEED_HOST();
    s_a2d_up = true;
    g_pool->bt.stack_up = 1;
    called(__func__, NULL);
    sim_worker_post(s_btc, job_a2d_init, (void *)1);
    return ESP_OK;
}

esp_err_t esp_a2d_sink_deinit(void)
{
    NEED_HOST();
    s_a2d_up = false;
    g_pool->bt.stack_up = 0;
    called(__func__, NULL);
    sim_worker_post(s_btc, job_a2d_init, NULL);
    return ESP_OK;
}

esp_err_t esp_a2d_register_callback(esp_a2d_cb_t cb)
{
    NEED_HOST();
    s_a2d_cb = cb;
    return ESP_OK;
}

esp_err_t esp_a2d_sink_register_data_callback(esp_a2d_sink_data_cb_t cb)
{
    NEED_HOST();
    s_data_cb = cb;
    return ESP_OK;
}

static void job_app_connect(void *arg)
{
    cJSON *m = cJSON_CreateObject();
    char bda[18];
    bda_text(arg, bda);
    cJSON_AddStringToObject(m, "bda", bda);
    cJSON_AddBoolToObject(m, "force", true);
    do_connect(m);
    cJSON_Delete(m);
    free(arg);
}

esp_err_t esp_a2d_sink_connect(esp_bd_addr_t bda)
{
    NEED_HOST();
    uint8_t *copy = malloc(6);
    memcpy(copy, bda, 6);
    called(__func__, NULL);
    sim_worker_post(s_btc, job_app_connect, copy);
    return ESP_OK;
}

static void job_app_disconnect(void *arg)
{
    do_disconnect(false);
}

esp_err_t esp_a2d_sink_disconnect(esp_bd_addr_t bda)
{
    NEED_HOST();
    called(__func__, NULL);
    sim_worker_post(s_btc, job_app_disconnect, NULL);
    return ESP_OK;
}

static void job_set_delay(void *arg)
{
    esp_a2d_cb_param_t p = {0};
    p.a2d_set_delay_value_stat.set_state = ESP_A2D_SET_SUCCESS;
    p.a2d_set_delay_value_stat.delay_value = s_delay;
    a2d(ESP_A2D_SNK_SET_DELAY_VALUE_EVT, &p);
}

esp_err_t esp_a2d_sink_set_delay_value(uint16_t v)
{
    NEED_HOST();
    s_delay = v;
    called(__func__, "delay_value", v, NULL);
    sim_worker_post(s_btc, job_set_delay, NULL);
    return ESP_OK;
}

static void job_get_delay(void *arg)
{
    esp_a2d_cb_param_t p = {0};
    p.a2d_get_delay_value_stat.delay_value = s_delay;
    a2d(ESP_A2D_SNK_GET_DELAY_VALUE_EVT, &p);
}

esp_err_t esp_a2d_sink_get_delay_value(void)
{
    NEED_HOST();
    sim_worker_post(s_btc, job_get_delay, NULL);
    return ESP_OK;
}

/* ---- AVRCP controller ---- */

#define NEED_CT() do { if (!s_ct_up || !s_phone.avrc) return ESP_ERR_INVALID_STATE; } while (0)

esp_err_t esp_avrc_ct_init(void)
{
    NEED_HOST();
    if (s_a2d_up) {
        return ESP_ERR_INVALID_STATE;   /* must come before A2DP */
    }
    s_ct_up = true;
    called(__func__, NULL);
    return ESP_OK;
}

esp_err_t esp_avrc_ct_deinit(void)
{
    s_ct_up = false;
    return ESP_OK;
}

esp_err_t esp_avrc_ct_register_callback(esp_avrc_ct_cb_t cb)
{
    NEED_HOST();
    s_ct_cb = cb;
    return ESP_OK;
}

esp_err_t esp_avrc_ct_send_get_rn_capabilities_cmd(uint8_t tl)
{
    NEED_CT();
    called(__func__, "tl", tl, NULL);
    sim_worker_post(s_btc, job_caps, NULL);
    return ESP_OK;
}

esp_err_t esp_avrc_ct_send_metadata_cmd(uint8_t tl, uint8_t mask)
{
    NEED_CT();
    called(__func__, "tl", tl, "attr_mask", mask, NULL);
    sim_worker_post(s_btc, job_metadata, (void *)(intptr_t)mask);
    return ESP_OK;
}

esp_err_t esp_avrc_ct_send_register_notification_cmd(uint8_t tl, uint8_t event, uint32_t param)
{
    NEED_CT();
    called(__func__, "tl", tl, "event_id", event, "param", (int)param, NULL);
    if (event < 16 && (s_phone.caps & (1 << event))) {
        s_phone.registered |= 1 << event;
    }
    return ESP_OK;
}

esp_err_t esp_avrc_ct_send_get_play_status_cmd(uint8_t tl)
{
    NEED_CT();
    called(__func__, "tl", tl, NULL);
    sim_worker_post(s_btc, job_play_status, NULL);
    return ESP_OK;
}

esp_err_t esp_avrc_ct_send_passthrough_cmd(uint8_t tl, uint8_t code, uint8_t state)
{
    NEED_CT();
    called(__func__, "tl", tl, "key_code", code, "key_state", state, NULL);
    sim_worker_post(s_btc, job_passthrough, (void *)(uintptr_t)(tl << 16 | code << 8 | state));
    return ESP_OK;
}

esp_err_t esp_avrc_ct_send_set_absolute_volume_cmd(uint8_t tl, uint8_t volume)
{
    NEED_CT();
    called(__func__, "tl", tl, "volume", volume, NULL);
    sim_worker_post(s_btc, job_volume_rsp, (void *)(intptr_t)volume);
    return ESP_OK;
}

esp_err_t esp_avrc_ct_cover_art_connect(uint16_t mtu)
{
    NEED_CT();
    called(__func__, "mtu", mtu, NULL);
    sim_worker_post(s_btc, job_art_connect, (void *)1);
    return ESP_OK;
}

esp_err_t esp_avrc_ct_cover_art_disconnect(void)
{
    NEED_CT();
    called(__func__, NULL);
    sim_worker_post(s_btc, job_art_connect, NULL);
    return ESP_OK;
}

esp_err_t esp_avrc_ct_cover_art_get_linked_thumbnail(uint8_t *handle)
{
    NEED_CT();
    if (!s_phone.art_connected) {
        return ESP_ERR_INVALID_STATE;
    }
    called(__func__, NULL);
    sim_worker_post(s_btc, job_art_get, NULL);
    return ESP_OK;
}

/* ---- AVRCP target ---- */

esp_err_t esp_avrc_tg_init(void)
{
    NEED_HOST();
    if (s_a2d_up) {
        return ESP_ERR_INVALID_STATE;
    }
    s_tg_up = true;
    called(__func__, NULL);
    return ESP_OK;
}

esp_err_t esp_avrc_tg_deinit(void)
{
    s_tg_up = false;
    return ESP_OK;
}

esp_err_t esp_avrc_tg_register_callback(esp_avrc_tg_cb_t cb)
{
    NEED_HOST();
    s_tg_cb = cb;
    return ESP_OK;
}

bool esp_avrc_rn_evt_bit_mask_operation(esp_avrc_bit_mask_op_t op, esp_avrc_rn_evt_cap_mask_t *events,
                                        esp_avrc_rn_event_ids_t event)
{
    if (!events || event >= ESP_AVRC_RN_MAX_EVT) {
        return false;
    }
    uint16_t bit = 1 << event;
    if (op == ESP_AVRC_BIT_MASK_OP_TEST) {
        return events->bits & bit;
    }
    events->bits = op == ESP_AVRC_BIT_MASK_OP_SET ? events->bits | bit : events->bits & ~bit;
    return true;
}

esp_err_t esp_avrc_tg_get_rn_evt_cap(esp_avrc_rn_evt_cap_t cap, esp_avrc_rn_evt_cap_mask_t *set)
{
    if (!set) {
        return ESP_ERR_INVALID_ARG;
    }
    set->bits = cap == ESP_AVRC_RN_CAP_ALLOWED_EVT ? 1 << ESP_AVRC_RN_VOLUME_CHANGE : s_tg_evts.bits;
    return ESP_OK;
}

esp_err_t esp_avrc_tg_set_rn_evt_cap(const esp_avrc_rn_evt_cap_mask_t *set)
{
    if (!set || (set->bits & ~(1 << ESP_AVRC_RN_VOLUME_CHANGE))) {
        return ESP_ERR_INVALID_ARG;     /* the only one Bluedroid allows */
    }
    s_tg_evts = *set;
    return ESP_OK;
}

static void job_register_volume(void *arg)
{
    gap();
    register_volume();
}

esp_err_t esp_avrc_tg_send_rn_rsp(esp_avrc_rn_event_ids_t event, esp_avrc_rn_rsp_t rsp, esp_avrc_rn_param_t *param)
{
    if (!s_tg_up || !s_phone.avrc) {
        return ESP_ERR_INVALID_STATE;
    }
    called(__func__, "event_id", (int)event, "rsp", (int)rsp, "volume", param ? param->volume : -1, NULL);
    if (event == ESP_AVRC_RN_VOLUME_CHANGE && param) {
        s_phone.volume = param->volume;
        if (rsp == ESP_AVRC_RN_RSP_CHANGED) {
            sim_worker_post(s_btc, job_register_volume, NULL);  /* phones ask again right away */
        }
    }
    return ESP_OK;
}
