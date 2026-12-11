/* wf_v6_fw.inc – included mid-file in spectrogram.c */

typedef struct { uint32_t ts; uint16_t flags; uint16_t sat_ch; uint32_t sat_lost; float dose; } wf_row_meta_t; /* 16 B per ring row; dose = one value for segment and export */
#define WF_ROW_META_DOSE 1
static wf_row_meta_t *s_meta;            /* ring, parallel to s_ring (PSRAM) */
static wf6_state_t    s_v6;              /* writer state (under FSLOCK) */
static wf6_blob_t     s_blob;            /* in-memory copy of NVS blob "wf_seg" */
static uint16_t       s_pending_flags;   /* row bits to carry into next ring row */
static bool           s_carry_reset;     /* device-reset seen on a skipped zero row */
static uint32_t       s_open_row_seq;    /* row_seq that opens a new segment */
static uint32_t       s_seg_rec_session, s_seg_hdr_crc, s_seg_first_seq, s_seg_last_seq;
static uint32_t       s_seg_sat_rows, s_seg_sat_lost, s_seg_close_flags;
static uint32_t       s_sat_rows, s_sat_lost_total, s_tail_lost, s_resync_no_row;
static uint32_t       s_seg_evicted_delivered, s_cleared_segs;

/* ---- NVS ops ---- */

static void v6_nvs_set_u32(void *ctx, const char *key, uint32_t val)
{
    nvs_set_u32(*(nvs_handle_t *)ctx, key, val);
}

static void v6_nvs_set_blob(void *ctx, const char *key, const void *data, size_t len)
{
    nvs_set_blob(*(nvs_handle_t *)ctx, key, data, len);
}

static void v6_nvs_do_commit(void *ctx)
{
    if (nvs_commit(*(nvs_handle_t *)ctx) != ESP_OK) ESP_LOGE(TAG, "wf_seg commit failed");
}

static const wf6_nvs_ops_t v6_ops = {
    .set_u32  = v6_nvs_set_u32,
    .set_blob = v6_nvs_set_blob,
    .commit   = v6_nvs_do_commit,
};

/* ---- blob persistence ---- */

static void v6_blob_commit(void)
{
    wait_flash_quiet();
    nvs_handle_t h;
    if (nvs_open(WF_SETTINGS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed in v6_blob_commit");
        return;
    }
    wf6_nvs_commit(&v6_ops, &h, &s_blob);
    nvs_close(h);
}

static void v6_blob_load(nvs_handle_t h)
{
    size_t len = sizeof(s_blob);
    if (nvs_get_blob(h, "wf_seg", &s_blob, &len) != ESP_OK || len != sizeof(s_blob))
        memset(&s_blob, 0, sizeof(s_blob));
}

/* ---- session lifecycle ---- */

static void v6_new_session(bool from_restore)
{
    wf6_new_session(&s_v6, esp_random(), s_seg_seq, from_restore);
    s_pending_flags = 0;
    s_carry_reset   = false;
}

static void v6_end_session(uint32_t unwritten, bool shutdown)
{
    uint32_t lost = wf6_sat_add(unwritten, s_v6.rows_lost_pending);
    s_v6.rows_lost_total    = wf6_sat_add(s_v6.rows_lost_total, unwritten);
    s_v6.rows_lost_pending  = 0;

    if (!wf6_blob_usable(&s_blob, s_seg_seq)) return;

    if (s_seg_fp) wf6_blob_not_finalized(&s_blob);
    wf6_blob_end_session(&s_blob, lost);

    if (shutdown && lost > 0 && wf6_blob_last_ok(&s_blob))
        s_blob.gap_causes |= ASWF6_F_GAP_SHUTDOWN;

    v6_blob_commit();
}

/* ---- segment registry / clear ---- */

static void v6_clear_range(uint32_t *count, uint32_t *min_seq, uint32_t *max_seq)
{
    *count = 0; *min_seq = 0; *max_seq = 0;
    LOCK();
    for (size_t i = 0; i < WF_REG_CAP; i++) {
        if (!s_seg_reg[i].valid || s_seg_reg[i].seg_seq == 0) continue;
        uint32_t seq = s_seg_reg[i].seg_seq;
        (*count)++;
        if (*min_seq == 0 || seq < *min_seq) *min_seq = seq;
        if (seq > *max_seq) *max_seq = seq;
    }
    UNLOCK();
}

static void v6_on_cleared(uint32_t count, uint32_t min_seq, uint32_t max_seq)
{
    s_cleared_segs = count;
    s_v6.rows_lost_total   = 0;
    s_sat_rows = s_sat_lost_total = s_tail_lost = s_resync_no_row = s_seg_evicted_delivered = 0;

    if (count) {
        if (!wf6_blob_usable(&s_blob, s_seg_seq))
            wf6_blob_opened(&s_blob, s_seg_seq, s_v6.rec_session);
        wf6_blob_cleared(&s_blob, min_seq, max_seq);
        v6_blob_commit();
    }
    v6_new_session(false);
}

/* ---- segment open / reset ---- */

static void v6_seg_opened(uint32_t seg_seq)
{
    wf6_blob_opened(&s_blob, seg_seq, s_v6.rec_session);
    v6_blob_commit();
}

static void v6_seg_reset(void)
{
    s_seg_rec_session = s_v6.rec_session;
    s_seg_first_seq   = s_seg_last_seq = s_open_row_seq;
    s_seg_sat_rows    = 0;
    s_seg_sat_lost    = 0;
    s_seg_close_flags = 0;
}

/* ---- trailer ---- */

static bool v6_trailer_write(FILE *f)
{
    time_t now = time(NULL);
    aswf6_trailer_t t = {
        .rows           = s_seg_rows,
        .row_seq_first  = s_seg_first_seq,
        .row_seq_last   = s_seg_last_seq,
        .seg_seq        = s_seg_seq,
        .rec_session    = s_seg_rec_session,
        .hdr_crc32      = s_seg_hdr_crc,
        .sat_rows       = s_seg_sat_rows,
        .sat_lost_total = s_seg_sat_lost,
        .rows_lost_in   = 0,
        .seg_flags      = s_seg_close_flags,
        .saved_at       = now >= (time_t)WF_SANE_EPOCH ? (uint32_t)now : 0,
    };
    uint8_t b[ASWF6_TRAILER];
    aswf6_trailer_pack(b, &t);
    return fwrite(b, 1, sizeof(b), f) == sizeof(b);
}

/* ---- finalize ---- */

static void v6_seg_finalized(uint32_t fin_err)
{
    if (wf6_blob_usable(&s_blob, s_seg_seq)) {
        wf6_blob_finalized(&s_blob, fin_err);
        v6_blob_commit();
    }
}

/* ---- row packing & accounting ---- */

static void v6_row_pack(uint8_t *pack, const uint8_t *spectrum,
                        uint16_t dur, float temp, float dose,
                        const wf_row_meta_t *m, uint32_t g)
{
    memcpy(pack, spectrum, ASWF6_SPECTRUM);
    float nanv = __builtin_nanf("");
    aswf6_row_t r = {
        .duration     = dur,
        .timestamp    = m->ts,
        .latitude     = nanv,
        .longitude    = nanv,
        .dose_rate    = dose,
        .temperature  = temp,
        .rec_session  = s_v6.rec_session,
        .row_seq      = g,
        .row_flags    = (uint16_t)(m->flags | wf6_writer_flags(&s_v6, g)),
        .sat_ch       = m->sat_ch,
        .sat_lost     = m->sat_lost,
    };
    aswf6_row_tail(pack + ASWF6_SPECTRUM, pack, &r);
}

static void v6_row_account(const wf_row_meta_t *m, uint32_t g)
{
    if (s_seg_rows == 0) s_seg_first_seq = g;
    s_seg_last_seq = g;

    if (m->flags & ASWF6_F_SAT) {
        s_seg_sat_rows++;
        s_sat_rows++;
    }
    s_seg_sat_lost   = wf6_sat_add(s_seg_sat_lost, m->sat_lost);
    s_sat_lost_total = wf6_sat_add(s_sat_lost_total, m->sat_lost);

    wf6_row_written(&s_v6, g);
}

/* ---- producer-side row meta ---- */

static void v6_row_meta(wf_row_meta_t *m, uint16_t sat_ch, uint32_t sat_lost,
                        bool device_reset, bool dev_time_back)
{
    time_t now = time(NULL);
    bool   synced = now >= (time_t)WF_SANE_EPOCH;

    LOCK();   /* s_pending_flags is also changed by flush_tail under LOCK */
    m->ts = synced ? (uint32_t)now : 0;
    m->flags = wf6_producer_flags(sat_ch,
                                  device_reset || s_carry_reset,
                                  dev_time_back,
                                  synced,
                                  s_pending_flags);
    m->sat_ch   = sat_ch;
    m->sat_lost = sat_lost;

    s_pending_flags = 0;
    s_carry_reset   = false;
    UNLOCK();
}

/* ---- resync without a row ---- */

static void v6_resync_no_row(void)
{
    LOCK();
    s_resync_no_row++;
    s_pending_flags |= ASWF6_F_RESYNC_BEFORE;
    UNLOCK();
}

/* ---- baseline CRC ---- */

static uint32_t v6_baseline_crc(void)
{
    if (s_baseline)
        return aswf6_crc32((const uint8_t *)s_baseline, WF_BASELINE_BYTES);
    /* all-zero baseline: compute CRC in 256-byte chunks */
    static const uint8_t zero[256] = {0};
    uint32_t crc = 0xFFFFFFFF;
    size_t   rem = WF_BASELINE_BYTES;
    while (rem > 0) {
        size_t chunk = rem < sizeof(zero) ? rem : sizeof(zero);
        crc = aswf6_crc32_upd(crc, zero, chunk);
        rem -= chunk;
    }
    return crc ^ 0xFFFFFFFF;
}

/* ---- public ring-row reader ---- */

bool spectrogram_copy_ring_row_ex(uint32_t g, uint32_t epoch,
                                  uint16_t *dst, wf_row_info_t *info)
{
    bool ok = false;
    uint32_t slot = 0;
    LOCK();
    if (dst && info && s_ring && s_meta &&
        epoch == s_wf_epoch &&
        wf6_ring_slot(g, s_status.total_rows, s_count, s_capacity, s_head, &slot)) {
        memcpy(dst, s_ring + (size_t)slot * WF_CHANNELS, WF_ROW_BYTES);
        info->dur     = s_dur[slot];
        info->temp    = s_temp[slot];
        info->ts      = s_meta[slot].ts;
        info->flags   = s_meta[slot].flags;
        info->sat_ch  = s_meta[slot].sat_ch;
        info->sat_lost= s_meta[slot].sat_lost;
        info->dose    = s_meta[slot].dose;
        ok = true;
    }
    UNLOCK();
    return ok;
}
