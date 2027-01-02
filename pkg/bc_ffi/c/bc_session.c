#include "bc_internal.h"
#include <objbase.h>

#define BC_MAX_SESSIONS 8
#define BC_MAX_PKT_Q 2048u

typedef struct QueuedPkt {
    BcPacketHeader hdr;
    uint8_t *data;
} QueuedPkt;

typedef struct BcSession {
    uint64_t id;
    volatile LONG stop;
    BcSessionConfig cfg;
    BcDisplayInfo disp;
    uint32_t out_w;
    uint32_t out_h;
    uint32_t fps;
    uint32_t tracks;

    SRWLOCK lock;
    QueuedPkt pkts[BC_MAX_PKT_Q];
    size_t q_head;
    size_t q_count;

    uint8_t vcfg[256];
    size_t vcfg_len;

    uint8_t *prev_buf;
    size_t prev_cap;
    uint32_t prev_w;
    uint32_t prev_h;
    uint64_t prev_seq;

    uint8_t *snap_buf;
    size_t snap_cap;
    uint32_t snap_w;
    uint32_t snap_h;
    uint64_t snap_seq;

    BcAudioEngine *audio;
    volatile LONGLONG rtmp_handles[4];
    HANDLE worker;

    SRWLOCK scene_lock;
    BcSceneLayer scene_layers[16];
    uint32_t scene_count;
    uint32_t scene_ver;
    bool scene_explicit;
    uint32_t transition_kind;
    uint32_t transition_ms;
    uint32_t transition_ver;
    uint64_t transition_start_ms;
    volatile LONG force_keyframe_req;

    SRWLOCK enc_lock;
    CONDITION_VARIABLE enc_cv;
    void *enc_pending_tex;
    bool enc_has_tex;
    volatile LONG enc_stop;
    BcVideoEncoder *enc_v;
    BcAacEncoder *enc_a[4];
    HANDLE enc_thread;
} BcSession;

static SRWLOCK g_sess_lock = SRWLOCK_INIT;
static BcSession *g_sessions[BC_MAX_SESSIONS] = {0};
static uint64_t g_next_sess_id = 1;

static void emit_pkt_cb(void *ctx, const BcEncodedPacket *pkt) {
    BcSession *s = (BcSession *)ctx;
    if (pkt->track_id == 1 || pkt->track_id == 2) {
        uint32_t dts_ms = (pkt->track_id == 1)
            ? (uint32_t)(pkt->dts / 90ULL)
            : (uint32_t)(pkt->dts / 48ULL);
        for (int i = 0; i < 4; i++) {
            uint64_t rh = (uint64_t)InterlockedCompareExchange64(&s->rtmp_handles[i], 0, 0);
            if (rh != 0) {
                (void)bc_rtmp_push_packet(rh, pkt->track_id, dts_ms, pkt->keyframe, pkt->data, pkt->len);
            }
        }
    }
    uint8_t *cp = (uint8_t *)malloc(pkt->len);
    if (!cp) return;
    memcpy(cp, pkt->data, pkt->len);
    AcquireSRWLockExclusive(&s->lock);
    if (s->q_count >= BC_MAX_PKT_Q) {
        free(s->pkts[s->q_head].data);
        s->pkts[s->q_head].data = NULL;
        s->q_head = (s->q_head + 1) % BC_MAX_PKT_Q;
        s->q_count--;
    }
    size_t idx = (s->q_head + s->q_count) % BC_MAX_PKT_Q;
    s->pkts[idx].hdr.track_id = pkt->track_id;
    s->pkts[idx].hdr.dts = pkt->dts;
    s->pkts[idx].hdr.duration = pkt->duration;
    s->pkts[idx].hdr.payload_len = (uint32_t)pkt->len;
    s->pkts[idx].hdr.keyframe = pkt->keyframe;
    s->pkts[idx].data = cp;
    s->q_count++;
    ReleaseSRWLockExclusive(&s->lock);
}

static void store_preview(BcSession *s, const uint8_t *bgra, uint32_t w, uint32_t h, bool also_snap) {
    size_t n = (size_t)w * (size_t)h * 4;
    AcquireSRWLockExclusive(&s->lock);
    if (s->prev_cap < n) {
        uint8_t *nb = (uint8_t *)realloc(s->prev_buf, n);
        if (nb) { s->prev_buf = nb; s->prev_cap = n; }
    }
    if (s->prev_buf && s->prev_cap >= n) {
        memcpy(s->prev_buf, bgra, n);
        s->prev_w = w;
        s->prev_h = h;
        s->prev_seq++;
    }
    if (also_snap) {
        if (s->snap_cap < n) {
            uint8_t *ns = (uint8_t *)realloc(s->snap_buf, n);
            if (ns) { s->snap_buf = ns; s->snap_cap = n; }
        }
        if (s->snap_buf && s->snap_cap >= n) {
            memcpy(s->snap_buf, bgra, n);
            s->snap_w = w;
            s->snap_h = h;
            s->snap_seq++;
        }
    }
    ReleaseSRWLockExclusive(&s->lock);
}

static void maybe_update_vcfg(BcSession *s, BcVideoEncoder *venc) {
    if (s->vcfg_len != 0) return;
    uint8_t tmp[256];
    size_t cl = bc_mf_video_copy_config(venc, tmp, sizeof(tmp));
    if (cl > 0) {
        AcquireSRWLockExclusive(&s->lock);
        memcpy(s->vcfg, tmp, cl);
        s->vcfg_len = cl;
        ReleaseSRWLockExclusive(&s->lock);
        for (int i = 0; i < 4; i++) {
            uint64_t rh = (uint64_t)InterlockedCompareExchange64(&s->rtmp_handles[i], 0, 0);
            if (rh != 0) (void)bc_rtmp_set_video_config(rh, tmp, cl);
        }
    }
}

static DWORD WINAPI encode_worker(LPVOID param) {
    BcSession *s = (BcSession *)param;
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    (void)CoInitializeEx(NULL, COINIT_MULTITHREADED);

    int16_t pcm_i16[2048];

    while (!InterlockedCompareExchange(&s->enc_stop, 0, 0)) {
        void *tex = NULL;
        AcquireSRWLockExclusive(&s->enc_lock);
        while (!s->enc_has_tex && !InterlockedCompareExchange(&s->enc_stop, 0, 0)) {
            SleepConditionVariableSRW(&s->enc_cv, &s->enc_lock, 10, 0);
        }
        if (s->enc_has_tex) {
            tex = s->enc_pending_tex;
            s->enc_has_tex = false;
            s->enc_pending_tex = NULL;
        }
        ReleaseSRWLockExclusive(&s->enc_lock);

        if (tex) {
            if (InterlockedExchange(&s->force_keyframe_req, 0) != 0) {
                bc_mf_video_force_keyframe(s->enc_v);
            }
            (void)bc_mf_video_encode_d3d11(s->enc_v, tex, emit_pkt_cb, s);
            maybe_update_vcfg(s, s->enc_v);
        }

        for (uint32_t ti = 0; ti < s->tracks; ti++) {
            while (s->enc_a[ti] && bc_audio_engine_try_pop_track_1024(s->audio, ti, pcm_i16)) {
                bc_mf_aac_encode_i16(s->enc_a[ti], 2u + ti, pcm_i16, emit_pkt_cb, s);
            }
        }
    }

    CoUninitialize();
    return 0;
}

static void fit_contain_rect(
    uint32_t sw, uint32_t sh,
    uint32_t cw, uint32_t ch,
    float cl, float ct, float cr, float cb,
    float bx, float by, float bw, float bh,
    float *ox, float *oy, float *ow, float *oh
) {
    float eff_w = (float)sw * ((1.0f - cl - cr) > 0.05f ? (1.0f - cl - cr) : 0.05f);
    float eff_h = (float)sh * ((1.0f - ct - cb) > 0.05f ? (1.0f - ct - cb) : 0.05f);
    if (eff_w <= 0.0f || eff_h <= 0.0f || bw <= 0.0f || bh <= 0.0f || cw == 0 || ch == 0) {
        *ox = bx; *oy = by; *ow = bw; *oh = bh;
        return;
    }
    float px_sx = (float)cw / 1920.0f;
    float px_sy = (float)ch / 1080.0f;
    float px_bw = bw * px_sx;
    float px_bh = bh * px_sy;
    float sx = px_bw / eff_w;
    float sy = px_bh / eff_h;
    float s = sx < sy ? sx : sy;
    float rw = (eff_w * s) / px_sx;
    float rh = (eff_h * s) / px_sy;
    *ox = bx + (bw - rw) * 0.5f;
    *oy = by + (bh - rh) * 0.5f;
    *ow = rw;
    *oh = rh;
}

static void ensure_scene_camera(const BcSceneLayer *local_l, uint32_t local_c, BcCamera **cam_ptr, uint32_t *cam_idx_ptr) {
    bool need_cam = false;
    uint32_t want_cam_idx = 0;
    for (uint32_t i = 0; i < local_c; i++) {
        if (local_l[i].visible && local_l[i].kind == 2) {
            need_cam = true;
            want_cam_idx = local_l[i].source_index;
            break;
        }
    }
    if (need_cam) {
        if (!*cam_ptr || *cam_idx_ptr != want_cam_idx) {
            if (*cam_ptr) { bc_camera_close(*cam_ptr); *cam_ptr = NULL; }
            *cam_ptr = bc_camera_open(want_cam_idx);
            *cam_idx_ptr = want_cam_idx;
        }
    } else if (*cam_ptr) {
        bc_camera_close(*cam_ptr);
        *cam_ptr = NULL;
    }
}

static bool scene_is_default_display(const BcSceneLayer *layers, uint32_t count, bool explicit_scene) {
    if (!explicit_scene && count == 0) return true;
    if (count != 1) return false;
    const BcSceneLayer *l = &layers[0];
    if (l->kind != 0 || !l->visible || l->source_index != 0) return false;
    if (l->opacity < 0.995f) return false;
    if (l->crop_l > 0.001f || l->crop_t > 0.001f || l->crop_r > 0.001f || l->crop_b > 0.001f) return false;
    if (fabsf(l->x) > 1.0f || fabsf(l->y) > 1.0f) return false;
    if (fabsf(l->w - 1920.0f) > 2.0f || fabsf(l->h - 1080.0f) > 2.0f) return false;
    return true;
}

static void blit_layer_bgra(
    uint8_t *dst,
    uint32_t dw,
    uint32_t dh,
    const uint8_t *src,
    uint32_t sw,
    uint32_t sh,
    const BcSceneLayer *l
) {
    if (!dst || !src || sw == 0 || sh == 0 || dw == 0 || dh == 0) return;
    float sx_scale = (float)dw / 1920.0f;
    float sy_scale = (float)dh / 1080.0f;
    int32_t dx0 = (int32_t)(l->x * sx_scale);
    int32_t dy0 = (int32_t)(l->y * sy_scale);
    int32_t dlw = (int32_t)(l->w * sx_scale);
    int32_t dlh = (int32_t)(l->h * sy_scale);
    if (dlw < 2 || dlh < 2) return;
    float cl = l->crop_l < 0.0f ? 0.0f : (l->crop_l > 0.90f ? 0.90f : l->crop_l);
    float cr = l->crop_r < 0.0f ? 0.0f : (l->crop_r > 0.90f - cl ? 0.90f - cl : l->crop_r);
    float ct = l->crop_t < 0.0f ? 0.0f : (l->crop_t > 0.90f ? 0.90f : l->crop_t);
    float cb = l->crop_b < 0.0f ? 0.0f : (l->crop_b > 0.90f - ct ? 0.90f - ct : l->crop_b);
    uint32_t src_x0 = (uint32_t)(cl * (float)sw);
    uint32_t src_y0 = (uint32_t)(ct * (float)sh);
    uint32_t src_w = (uint32_t)((1.0f - cl - cr) * (float)sw);
    uint32_t src_h = (uint32_t)((1.0f - ct - cb) * (float)sh);
    if (src_w < 1) src_w = 1;
    if (src_h < 1) src_h = 1;
    float op = l->opacity < 0.0f ? 0.0f : (l->opacity > 1.0f ? 1.0f : l->opacity);
    uint32_t op_u8 = (uint32_t)(op * 255.0f + 0.5f);
    if (op_u8 == 0) return;
    int32_t iy0 = dy0 < 0 ? 0 : dy0;
    int32_t iy1 = (dy0 + dlh) > (int32_t)dh ? (int32_t)dh : (dy0 + dlh);
    int32_t ix0 = dx0 < 0 ? 0 : dx0;
    int32_t ix1 = (dx0 + dlw) > (int32_t)dw ? (int32_t)dw : (dx0 + dlw);
    if (ix0 >= ix1 || iy0 >= iy1) return;
    uint32_t x_step = (uint32_t)(((uint64_t)src_w << 16) / (uint64_t)dlw);
    uint32_t y_step = (uint32_t)(((uint64_t)src_h << 16) / (uint64_t)dlh);
    uint32_t x_start_fp = ((uint32_t)(ix0 - dx0) * x_step) + (src_x0 << 16);
    bool opaque_layer = (op_u8 >= 254u) && (l->kind != 3) && (l->kind != 4) && (l->kind != 5);
    for (int32_t dy = iy0; dy < iy1; dy++) {
        uint32_t sy = src_y0 + (((uint32_t)(dy - dy0) * y_step) >> 16);
        if (sy >= sh) sy = sh - 1;
        const uint32_t *srow32 = (const uint32_t *)(src + (size_t)sy * (size_t)sw * 4);
        uint32_t *drow32 = (uint32_t *)(dst + (size_t)dy * (size_t)dw * 4);
        uint32_t sx_fp = x_start_fp;
        if (opaque_layer) {
            for (int32_t dx = ix0; dx < ix1; dx++) {
                uint32_t sx = sx_fp >> 16;
                sx_fp += x_step;
                if (sx >= sw) sx = sw - 1;
                uint32_t usx = l->flip_h ? (sw - 1 - sx) : sx;
                drow32[dx] = srow32[usx] | 0xFF000000u;
            }
        } else {
            for (int32_t dx = ix0; dx < ix1; dx++) {
                uint32_t sx = sx_fp >> 16;
                sx_fp += x_step;
                if (sx >= sw) sx = sw - 1;
                uint32_t usx = l->flip_h ? (sw - 1 - sx) : sx;
                const uint8_t *sp = (const uint8_t *)&srow32[usx];
                uint8_t *dp = (uint8_t *)&drow32[dx];
                uint32_t sa = (sp[3] * op_u8 + 127u) / 255u;
                if (sa >= 254u) {
                    drow32[dx] = srow32[sx] | 0xFF000000u;
                } else if (sa > 0u) {
                    uint32_t inv = 255u - sa;
                    dp[0] = (uint8_t)((sp[0] * sa + dp[0] * inv) >> 8);
                    dp[1] = (uint8_t)((sp[1] * sa + dp[1] * inv) >> 8);
                    dp[2] = (uint8_t)((sp[2] * sa + dp[2] * inv) >> 8);
                    dp[3] = 255u;
                }
            }
        }
    }
}

static bool composite_scene_to_bgra(
    BcSession *s,
    const uint8_t *disp_bgra,
    uint32_t disp_w,
    uint32_t disp_h,
    BcCamera **cam_ptr,
    uint32_t *cam_idx_ptr,
    uint8_t **tmp_buf,
    size_t *tmp_cap,
    uint8_t *canvas,
    uint32_t cw,
    uint32_t ch
) {
    BcSceneLayer local[16];
    uint32_t cnt = 0;
    bool explicit_sc = false;
    AcquireSRWLockShared(&s->scene_lock);
    cnt = s->scene_count;
    explicit_sc = s->scene_explicit;
    if (cnt > 16) cnt = 16;
    if (cnt > 0) memcpy(local, s->scene_layers, (size_t)cnt * sizeof(BcSceneLayer));
    ReleaseSRWLockShared(&s->scene_lock);
    if (!explicit_sc && cnt == 0) return false;

    bool need_cam = false;
    uint32_t want_cam_idx = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        if (local[i].visible && local[i].kind == 2) {
            need_cam = true;
            want_cam_idx = local[i].source_index;
            break;
        }
    }
    if (need_cam) {
        if (!*cam_ptr || *cam_idx_ptr != want_cam_idx) {
            if (*cam_ptr) { bc_camera_close(*cam_ptr); *cam_ptr = NULL; }
            *cam_ptr = bc_camera_open(want_cam_idx);
            *cam_idx_ptr = want_cam_idx;
        }
    } else if (*cam_ptr) {
        bc_camera_close(*cam_ptr);
        *cam_ptr = NULL;
    }

    memset(canvas, 0, (size_t)cw * (size_t)ch * 4);
    for (uint32_t i = 0; i < cnt; i++) {
        const BcSceneLayer *l = &local[i];
        if (!l->visible) continue;
        if (l->kind == 0 && disp_bgra && disp_w > 0 && disp_h > 0) {
            blit_layer_bgra(canvas, cw, ch, disp_bgra, disp_w, disp_h, l);
        } else if (l->kind == 1) {
            uint64_t hwnd = bc_source_window_hwnd(l->source_index);
            uint32_t ww = 0, wh = 0;
            if (hwnd && bc_win_capture_bgra(hwnd, tmp_buf, tmp_cap, &ww, &wh)) {
                blit_layer_bgra(canvas, cw, ch, *tmp_buf, ww, wh, l);
            }
        } else if (l->kind == 2 && *cam_ptr) {
            uint32_t kw = 0, kh = 0;
            if (bc_camera_read_latest(*cam_ptr, tmp_buf, tmp_cap, &kw, &kh)) {
                blit_layer_bgra(canvas, cw, ch, *tmp_buf, kw, kh, l);
            }
        } else if (l->kind == 3) {
            uint32_t iw = 0, ih = 0;
            if (bc_load_image_bgra((const char *)l->text, tmp_buf, tmp_cap, &iw, &ih)) {
                blit_layer_bgra(canvas, cw, ch, *tmp_buf, iw, ih, l);
            }
        } else if (l->kind == 4) {
            uint32_t tw = 0, th = 0;
            if (bc_render_text_bgra((const char *)l->text, l->font_size, l->source_index, l->color_rgba, tmp_buf, tmp_cap, &tw, &th)) {
                blit_layer_bgra(canvas, cw, ch, *tmp_buf, tw, th, l);
            }
        } else if (l->kind == 5) {
            uint32_t bw = 0, bh = 0;
            if (bc_browser_copy_bgra(tmp_buf, tmp_cap, &bw, &bh)) {
                blit_layer_bgra(canvas, cw, ch, *tmp_buf, bw, bh, l);
            }
        }
    }
    return true;
}

static DWORD WINAPI session_worker(LPVOID param) {
    BcSession *s = (BcSession *)param;
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    (void)CoInitializeEx(NULL, COINIT_MULTITHREADED);

    uint32_t prev_w = (s->out_h > s->out_w) ? 720u : 1280u;
    uint32_t prev_h = (s->out_h > s->out_w) ? 1280u : 720u;
    double frame_ms = 1000.0 / (double)s->fps;

    if (s->cfg.preview_only) {
        uint32_t cap_pw = (s->out_h > s->out_w) ? 1280u : s->out_w;
        uint32_t cap_ph = (s->out_h > s->out_w) ? 720u : s->out_h;
        BcDxgiCap *dx = bc_dxgi_open(s->cfg.display_index, cap_pw, cap_ph, cap_pw, cap_ph, false);
        uint8_t *pbuf = NULL;
        size_t pcap = 0;
        uint8_t *gbuf = NULL;
        size_t gcap = 0;
        uint8_t *cbuf = NULL;
        size_t ccap = 0;
        uint8_t *tbuf = NULL;
        size_t tcap = 0;
        BcCamera *cam = NULL;
        uint32_t cam_idx = 0;
        BcCompositor *comp = dx ? bc_comp_create(bc_dxgi_device(dx), s->out_w, s->out_h) : NULL;
        uint32_t cur_slot = 0;
        uint32_t prev_slot = 1;
        bool has_prev_slot = false;
        uint32_t fails = 0;
        uint32_t last_scene_ver = 0;
        uint32_t last_tr_ver = 0;
        uint32_t last_br_seq = 0;

        LARGE_INTEGER pqpf = {0}, pqpc_start = {0}, pqpc_now = {0};
        QueryPerformanceFrequency(&pqpf);
        QueryPerformanceCounter(&pqpc_start);
        HANDLE ptimer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!ptimer) ptimer = CreateWaitableTimerW(NULL, FALSE, NULL);
        double pqpc_per_frame = (double)pqpf.QuadPart / (double)s->fps;
        uint64_t pframe_no = 0;

        while (!InterlockedCompareExchange(&s->stop, 0, 0)) {
            bool updated = false;
            uint32_t pw = cap_pw, ph = cap_ph;
            if (dx) {
                int r = bc_dxgi_capture_preview_bgra(dx, 0, &pbuf, &pcap, &pw, &ph);
                if (r > 0) { updated = true; fails = 0; }
                else if (r < 0) {
                    fails++;
                    if (fails >= 3) { bc_dxgi_close(dx); dx = NULL; }
                }
            } else {
                if (bc_gdi_capture_bgra(s->disp.x, s->disp.y, s->disp.width, s->disp.height, &gbuf, &gcap)) {
                    size_t need = (size_t)pw * (size_t)ph * 4;
                    if (pcap < need) {
                        uint8_t *nb = (uint8_t *)realloc(pbuf, need);
                        if (nb) { pbuf = nb; pcap = need; }
                    }
                    if (pbuf && pcap >= need) {
                        bc_scale_pitched_bgra_box(gbuf, s->disp.width, s->disp.height, (size_t)s->disp.width * 4, pw, ph, pbuf);
                        updated = true;
                    }
                }
            }
            uint32_t cur_ver = 0;
            bool cur_explicit = false;
            BcSceneLayer local_l[16];
            uint32_t local_c = 0;
            uint32_t tr_kind = 0, tr_ms = 0, cur_tr_ver = 0;
            uint64_t tr_start = 0;
            AcquireSRWLockShared(&s->scene_lock);
            local_c = s->scene_count > 16 ? 16 : s->scene_count;
            cur_ver = s->scene_ver;
            cur_explicit = s->scene_explicit;
            tr_kind = s->transition_kind;
            tr_ms = s->transition_ms;
            cur_tr_ver = s->transition_ver;
            tr_start = s->transition_start_ms;
            if (local_c > 0) memcpy(local_l, s->scene_layers, (size_t)local_c * sizeof(BcSceneLayer));
            ReleaseSRWLockShared(&s->scene_lock);
            bool scene_changed = (cur_ver != last_scene_ver);
            bool tr_changed = (cur_tr_ver != last_tr_ver);
            if (tr_changed && tr_ms > 0) {
                prev_slot = cur_slot;
                cur_slot = (cur_slot + 1u) % 2u;
                has_prev_slot = true;
                last_tr_ver = cur_tr_ver;
            }
            uint64_t now_ms = GetTickCount64();
            bool in_trans = (tr_ms > 0 && has_prev_slot && now_ms >= tr_start && (now_ms - tr_start) < tr_ms);
            ensure_scene_camera(local_l, local_c, &cam, &cam_idx);
            uint32_t cur_br_seq = bc_browser_frame_seq();
            bool br_updated = (cur_br_seq != last_br_seq);
            if ((updated || scene_changed || in_trans || cam != NULL || br_updated) && pbuf) {
                last_scene_ver = cur_ver;
                last_br_seq = cur_br_seq;
                if (comp && !scene_is_default_display(local_l, local_c, cur_explicit)) {
                    bc_comp_begin(comp, cur_slot);
                    for (uint32_t li = 0; li < local_c; li++) {
                        const BcSceneLayer *l = &local_l[li];
                        if (!l->visible) continue;
                        if (l->kind == 0 && pbuf) {
                            bc_comp_draw_bgra(comp, pbuf, pw, ph, l->x, l->y, l->w, l->h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                        } else if (l->kind == 1) {
                            uint64_t hwnd = bc_source_window_hwnd(l->source_index);
                            uint32_t ww = 0, wh = 0;
                            if (hwnd && bc_win_capture_bgra(hwnd, &tbuf, &tcap, &ww, &wh)) {
                                float fx = l->x, fy = l->y, fw = l->w, fh = l->h;
                                fit_contain_rect(ww, wh, s->out_w, s->out_h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->x, l->y, l->w, l->h, &fx, &fy, &fw, &fh);
                                bc_comp_draw_bgra(comp, tbuf, ww, wh, fx, fy, fw, fh, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                            }
                        } else if (l->kind == 2 && cam) {
                            uint32_t kw = 0, kh = 0;
                            if (bc_camera_read_latest(cam, &tbuf, &tcap, &kw, &kh)) {
                                float fx = l->x, fy = l->y, fw = l->w, fh = l->h;
                                fit_contain_rect(kw, kh, s->out_w, s->out_h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->x, l->y, l->w, l->h, &fx, &fy, &fw, &fh);
                                bc_comp_draw_bgra(comp, tbuf, kw, kh, fx, fy, fw, fh, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                            }
                        } else if (l->kind == 3) {
                            uint32_t iw = 0, ih = 0;
                            if (bc_load_image_bgra((const char *)l->text, &tbuf, &tcap, &iw, &ih)) {
                                float fx = l->x, fy = l->y, fw = l->w, fh = l->h;
                                fit_contain_rect(iw, ih, s->out_w, s->out_h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->x, l->y, l->w, l->h, &fx, &fy, &fw, &fh);
                                bc_comp_draw_bgra(comp, tbuf, iw, ih, fx, fy, fw, fh, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                            }
                        } else if (l->kind == 4) {
                            uint32_t tw = 0, th = 0;
                            if (bc_render_text_bgra((const char *)l->text, l->font_size, l->source_index, l->color_rgba, &tbuf, &tcap, &tw, &th)) {
                                float fx = l->x, fy = l->y, fw = l->w, fh = l->h;
                                fit_contain_rect(tw, th, s->out_w, s->out_h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->x, l->y, l->w, l->h, &fx, &fy, &fw, &fh);
                                bc_comp_draw_bgra(comp, tbuf, tw, th, fx, fy, fw, fh, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                            }
                        } else if (l->kind == 5) {
                            uint32_t bw = 0, bh = 0;
                            if (bc_browser_copy_bgra(&tbuf, &tcap, &bw, &bh)) {
                                bc_comp_draw_bgra(comp, tbuf, bw, bh, l->x, l->y, l->w, l->h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                            }
                        }
                    }
                    float tt = in_trans ? ((float)(now_ms - tr_start) / (float)tr_ms) : 1.0f;
                    uint32_t fslot = in_trans ? prev_slot : cur_slot;
                    if (bc_comp_transition_read_bgra(comp, fslot, cur_slot, 2u, tr_kind, tt, &cbuf, &ccap)) {
                        store_preview(s, cbuf, s->out_w, s->out_h, false);
                    }
                } else if (!scene_is_default_display(local_l, local_c, cur_explicit)) {
                    size_t need = (size_t)s->out_w * (size_t)s->out_h * 4;
                    if (ccap < need) {
                        uint8_t *nb = (uint8_t *)realloc(cbuf, need);
                        if (nb) { cbuf = nb; ccap = need; }
                    }
                    if (cbuf && ccap >= need && composite_scene_to_bgra(s, pbuf, pw, ph, &cam, &cam_idx, &tbuf, &tcap, cbuf, s->out_w, s->out_h)) {
                        store_preview(s, cbuf, s->out_w, s->out_h, false);
                    } else {
                        store_preview(s, pbuf, pw, ph, false);
                    }
                } else {
                    store_preview(s, pbuf, pw, ph, false);
                }
            }
            pframe_no++;
            QueryPerformanceCounter(&pqpc_now);
            LONGLONG target = pqpc_start.QuadPart + (LONGLONG)((double)pframe_no * pqpc_per_frame);
            LONGLONG rem = target - pqpc_now.QuadPart;
            if (rem > 0) {
                LONGLONG wait_100ns = (rem * 10000000LL) / pqpf.QuadPart;
                if (ptimer && wait_100ns > 5000LL) {
                    LARGE_INTEGER due;
                    due.QuadPart = -wait_100ns;
                    if (SetWaitableTimer(ptimer, &due, 0, NULL, NULL, FALSE)) {
                        WaitForSingleObject(ptimer, 50);
                    }
                }
            } else if (-rem > (LONGLONG)(pqpc_per_frame * 3.0)) {
                pqpc_start.QuadPart = pqpc_now.QuadPart - (LONGLONG)((double)pframe_no * pqpc_per_frame);
            }
        }
        if (ptimer) CloseHandle(ptimer);
        if (comp) bc_comp_destroy(comp);
        if (cam) bc_camera_close(cam);
        if (dx) bc_dxgi_close(dx);
        free(pbuf);
        free(gbuf);
        free(cbuf);
        free(tbuf);
        CoUninitialize();
        return 0;
    }

    bool is_portrait_enc = (s->out_h > s->out_w);
    uint32_t enc_cap_w = is_portrait_enc ? 1280u : s->out_w;
    uint32_t enc_cap_h = is_portrait_enc ? 720u : s->out_h;
    BcDxgiCap *dx = bc_dxgi_open(s->cfg.display_index, enc_cap_w, enc_cap_h, is_portrait_enc ? 1280u : prev_w, is_portrait_enc ? 720u : prev_h, !is_portrait_enc);
    BcCompositor *enc_comp = (is_portrait_enc && dx) ? bc_comp_create(bc_dxgi_device(dx), s->out_w, s->out_h) : NULL;
    BcVideoEncoder *venc = bc_mf_video_open(
        s->out_w,
        s->out_h,
        s->fps,
        s->cfg.bitrate_bps > 2000000u ? s->cfg.bitrate_bps : 2000000u,
        s->cfg.codec,
        is_portrait_enc ? NULL : bc_dxgi_device(dx)
    );
    if (!venc) {
        if (enc_comp) bc_comp_destroy(enc_comp);
        if (dx) bc_dxgi_close(dx);
        CoUninitialize();
        return 0;
    }
    BcAacEncoder *aencs[4] = {0};
    for (uint32_t i = 0; i < s->tracks; i++) {
        aencs[i] = bc_mf_aac_open(192000u);
    }
    uint8_t *nv12 = NULL;
    size_t nv12_cap = 0;
    uint8_t *pbuf = NULL;
    size_t pcap = 0;
    uint8_t *gbuf = NULL;
    size_t gcap = 0;
    uint8_t *sbuf = NULL;
    size_t scap = 0;
    uint8_t *ecbuf = NULL;
    size_t eccap = 0;
    uint8_t *etbuf = NULL;
    size_t etcap = 0;
    BcCamera *ecam = NULL;
    uint32_t ecam_idx = 0;
    int16_t pcm_i16[2048];
    uint32_t fails = 0;
    uint64_t frame_no = 0;
    double audio_accum = 0.0;
    uint32_t prev_step = s->cfg.preview_fps > 0 ? (s->fps / (s->cfg.preview_fps > s->fps ? s->fps : s->cfg.preview_fps)) : 0;
    if (s->cfg.preview_fps > 0 && prev_step == 0) prev_step = 1;

    RECT crop = {
        (LONG)s->cfg.crop_x,
        (LONG)s->cfg.crop_y,
        (LONG)(s->cfg.crop_x + s->cfg.crop_w),
        (LONG)(s->cfg.crop_y + s->cfg.crop_h)
    };
    size_t nv12_len = (size_t)s->out_w * (size_t)s->out_h * 3 / 2;

    LARGE_INTEGER qpf = {0}, qpc_start = {0}, qpc_now = {0};
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&qpc_start);
    HANDLE htimer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!htimer) htimer = CreateWaitableTimerW(NULL, FALSE, NULL);
    double qpc_per_frame = (double)qpf.QuadPart / (double)s->fps;

    uint64_t next_prev_qpc = (uint64_t)qpc_start.QuadPart;
    double qpc_per_prev = s->cfg.preview_fps > 0 ? ((double)qpf.QuadPart / (double)s->cfg.preview_fps) : 0.0;

    bool use_async_enc = (!enc_comp && dx != NULL && bc_mf_video_is_d3d11(venc));
    bool nv12_primed = false;
    if (use_async_enc) {
        s->enc_v = venc;
        for (uint32_t i = 0; i < 4; i++) s->enc_a[i] = aencs[i];
        s->enc_has_tex = false;
        s->enc_pending_tex = NULL;
        InterlockedExchange(&s->enc_stop, 0);
        s->enc_thread = CreateThread(NULL, 0, encode_worker, s, 0, NULL);
        if (!s->enc_thread) use_async_enc = false;
    }

    while (!InterlockedCompareExchange(&s->stop, 0, 0)) {
        QueryPerformanceCounter(&qpc_now);
        bool want_prev = false;
        if (qpc_per_prev > 0.0 && (uint64_t)qpc_now.QuadPart >= next_prev_qpc) {
            want_prev = true;
            next_prev_qpc = (uint64_t)qpc_now.QuadPart + (uint64_t)qpc_per_prev;
        }
        bool have_nv12 = false;
        bool encoded_gpu = false;
        bool prev_upd = false;

        if (enc_comp && dx) {
            uint32_t cw_e = 1280u, ch_e = 720u;
            int r = bc_dxgi_capture_preview_bgra(dx, 0, &pbuf, &pcap, &cw_e, &ch_e);
            if (r < 0) {
                fails++;
                if (fails >= 3) { bc_dxgi_close(dx); dx = NULL; }
            } else if (r > 0) {
                fails = 0;
            }
            if (pbuf && cw_e >= 2 && ch_e >= 2) {
                BcSceneLayer el[16];
                uint32_t ec = 0;
                AcquireSRWLockShared(&s->scene_lock);
                ec = s->scene_count > 16 ? 16 : s->scene_count;
                if (ec > 0) memcpy(el, s->scene_layers, (size_t)ec * sizeof(BcSceneLayer));
                ReleaseSRWLockShared(&s->scene_lock);
                ensure_scene_camera(el, ec, &ecam, &ecam_idx);
                bc_comp_begin(enc_comp, 0u);
                for (uint32_t li = 0; li < ec; li++) {
                    const BcSceneLayer *l = &el[li];
                    if (!l->visible) continue;
                    if (l->kind == 0) {
                        bc_comp_draw_bgra(enc_comp, pbuf, cw_e, ch_e, l->x, l->y, l->w, l->h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                    } else if (l->kind == 1) {
                        uint64_t hwnd = bc_source_window_hwnd(l->source_index);
                        uint32_t ww = 0, wh = 0;
                        if (hwnd && bc_win_capture_bgra(hwnd, &etbuf, &etcap, &ww, &wh)) {
                            float fx = l->x, fy = l->y, fw = l->w, fh = l->h;
                            fit_contain_rect(ww, wh, s->out_w, s->out_h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->x, l->y, l->w, l->h, &fx, &fy, &fw, &fh);
                            bc_comp_draw_bgra(enc_comp, etbuf, ww, wh, fx, fy, fw, fh, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                        }
                    } else if (l->kind == 2 && ecam) {
                        uint32_t kw = 0, kh = 0;
                        if (bc_camera_read_latest(ecam, &etbuf, &etcap, &kw, &kh)) {
                            float fx = l->x, fy = l->y, fw = l->w, fh = l->h;
                            fit_contain_rect(kw, kh, s->out_w, s->out_h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->x, l->y, l->w, l->h, &fx, &fy, &fw, &fh);
                            bc_comp_draw_bgra(enc_comp, etbuf, kw, kh, fx, fy, fw, fh, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                        }
                    } else if (l->kind == 3) {
                        uint32_t iw = 0, ih = 0;
                        if (bc_load_image_bgra((const char *)l->text, &etbuf, &etcap, &iw, &ih)) {
                            float fx = l->x, fy = l->y, fw = l->w, fh = l->h;
                            fit_contain_rect(iw, ih, s->out_w, s->out_h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->x, l->y, l->w, l->h, &fx, &fy, &fw, &fh);
                            bc_comp_draw_bgra(enc_comp, etbuf, iw, ih, fx, fy, fw, fh, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                        }
                    } else if (l->kind == 4) {
                        uint32_t tw = 0, th = 0;
                        if (bc_render_text_bgra((const char *)l->text, l->font_size, l->source_index, l->color_rgba, &etbuf, &etcap, &tw, &th)) {
                            float fx = l->x, fy = l->y, fw = l->w, fh = l->h;
                            fit_contain_rect(tw, th, s->out_w, s->out_h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->x, l->y, l->w, l->h, &fx, &fy, &fw, &fh);
                            bc_comp_draw_bgra(enc_comp, etbuf, tw, th, fx, fy, fw, fh, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                        }
                    } else if (l->kind == 5) {
                        uint32_t bw = 0, bh = 0;
                        if (bc_browser_copy_bgra(&etbuf, &etcap, &bw, &bh)) {
                            bc_comp_draw_bgra(enc_comp, etbuf, bw, bh, l->x, l->y, l->w, l->h, l->crop_l, l->crop_t, l->crop_r, l->crop_b, l->opacity, l->blur_strength, l->flip_h, l->corner_radius, l->border_width, l->border_rgba);
                        }
                    }
                }
                if (bc_comp_transition_read_bgra(enc_comp, 0u, 0u, 2u, 0u, 1.0f, &ecbuf, &eccap)) {
                    if (nv12_cap < nv12_len) {
                        uint8_t *nb = (uint8_t *)realloc(nv12, nv12_len);
                        if (nb) { nv12 = nb; nv12_cap = nv12_len; }
                    }
                    if (nv12 && nv12_cap >= nv12_len) {
                        bc_bgra_to_nv12(ecbuf, s->out_w, s->out_h, nv12);
                        have_nv12 = true;
                        nv12_primed = true;
                    }
                    if (want_prev) {
                        if (s->out_w == prev_w && s->out_h == prev_h) {
                            store_preview(s, ecbuf, prev_w, prev_h, true);
                        } else {
                            size_t pn = (size_t)prev_w * (size_t)prev_h * 4;
                            if (scap < pn) {
                                uint8_t *nb = (uint8_t *)realloc(sbuf, pn);
                                if (nb) { sbuf = nb; scap = pn; }
                            }
                            if (sbuf && scap >= pn) {
                                bc_scale_pitched_bgra_box(ecbuf, s->out_w, s->out_h, (size_t)s->out_w * 4, prev_w, prev_h, sbuf);
                                store_preview(s, sbuf, prev_w, prev_h, true);
                            }
                        }
                    }
                } else if (nv12_primed && nv12 && nv12_cap >= nv12_len) {
                    have_nv12 = true;
                }
            }
        } else if (dx && bc_mf_video_is_d3d11(venc)) {
            void *gpu_nv12 = NULL;
            int r = bc_dxgi_capture_nv12_gpu(dx, 0, crop, want_prev, &gpu_nv12, &pbuf, &pcap, &prev_upd);
            if (r > 0 && gpu_nv12) {
                fails = 0;
                if (prev_upd && pbuf) {
                    store_preview(s, pbuf, prev_w, prev_h, false);
                }
                if (use_async_enc) {
                    AcquireSRWLockExclusive(&s->enc_lock);
                    s->enc_pending_tex = gpu_nv12;
                    s->enc_has_tex = true;
                    ReleaseSRWLockExclusive(&s->enc_lock);
                    WakeConditionVariable(&s->enc_cv);
                    encoded_gpu = true;
                } else if (bc_mf_video_encode_d3d11(venc, gpu_nv12, emit_pkt_cb, s)) {
                    encoded_gpu = true;
                }
            } else if (r < 0) {
                fails++;
                if (fails >= 3) { bc_dxgi_close(dx); dx = NULL; }
            }
        } else if (dx) {
            int r = bc_dxgi_capture_nv12_and_preview(dx, 0, crop, want_prev, &nv12, &nv12_cap, &pbuf, &pcap, &prev_upd);
            if (r > 0) {
                have_nv12 = true;
                fails = 0;
                if (prev_upd && pbuf) {
                    store_preview(s, pbuf, prev_w, prev_h, false);
                }
            } else if (r < 0) {
                fails++;
                if (fails >= 3) { bc_dxgi_close(dx); dx = NULL; }
            }
        }

        if (!encoded_gpu && !have_nv12 && !is_portrait_enc) {
            uint32_t cw = s->cfg.crop_w >= 2 ? s->cfg.crop_w : s->disp.width;
            uint32_t ch = s->cfg.crop_h >= 2 ? s->cfg.crop_h : s->disp.height;
            if (bc_gdi_capture_bgra(s->disp.x + (int32_t)s->cfg.crop_x, s->disp.y + (int32_t)s->cfg.crop_y, cw, ch, &gbuf, &gcap)) {
                size_t sn = (size_t)s->out_w * (size_t)s->out_h * 4;
                if (scap < sn) {
                    uint8_t *nb = (uint8_t *)realloc(sbuf, sn);
                    if (nb) { sbuf = nb; scap = sn; }
                }
                if (nv12_cap < nv12_len) {
                    uint8_t *nb = (uint8_t *)realloc(nv12, nv12_len);
                    if (nb) { nv12 = nb; nv12_cap = nv12_len; }
                }
                if (sbuf && nv12 && scap >= sn && nv12_cap >= nv12_len) {
                    bc_scale_pitched_bgra_box(gbuf, cw, ch, (size_t)cw * 4, s->out_w, s->out_h, sbuf);
                    bc_bgra_to_nv12(sbuf, s->out_w, s->out_h, nv12);
                    have_nv12 = true;
                    if (want_prev) {
                        size_t pn = (size_t)prev_w * (size_t)prev_h * 4;
                        if (pcap < pn) {
                            uint8_t *nb = (uint8_t *)realloc(pbuf, pn);
                            if (nb) { pbuf = nb; pcap = pn; }
                        }
                        if (pbuf && pcap >= pn) {
                            bc_scale_pitched_bgra_box(sbuf, s->out_w, s->out_h, (size_t)s->out_w * 4, prev_w, prev_h, pbuf);
                            store_preview(s, pbuf, prev_w, prev_h, false);
                        }
                        store_preview(s, sbuf, s->out_w, s->out_h, true);
                    }
                }
            }
        }

        if (!encoded_gpu && have_nv12 && nv12) {
            bc_mf_video_encode_nv12(venc, nv12, nv12_len, emit_pkt_cb, s);
        }
        if (!use_async_enc) {
            if (encoded_gpu || have_nv12) maybe_update_vcfg(s, venc);
            for (uint32_t ti = 0; ti < s->tracks; ti++) {
                while (aencs[ti] && bc_audio_engine_try_pop_track_1024(s->audio, ti, pcm_i16)) {
                    bc_mf_aac_encode_i16(aencs[ti], 2u + ti, pcm_i16, emit_pkt_cb, s);
                }
            }
        }

        frame_no++;
        QueryPerformanceCounter(&qpc_now);
        LONGLONG target_qpc = qpc_start.QuadPart + (LONGLONG)((double)frame_no * qpc_per_frame);
        LONGLONG rem_qpc = target_qpc - qpc_now.QuadPart;
        if (rem_qpc > 0) {
            LONGLONG wait_100ns = (rem_qpc * 10000000LL) / qpf.QuadPart;
            if (htimer && wait_100ns > 2000LL) {
                LARGE_INTEGER due;
                due.QuadPart = -wait_100ns;
                if (SetWaitableTimer(htimer, &due, 0, NULL, NULL, FALSE)) {
                    WaitForSingleObject(htimer, 100);
                }
            }
        } else if (-rem_qpc > (LONGLONG)(qpc_per_frame * 3.0)) {
            qpc_start.QuadPart = qpc_now.QuadPart - (LONGLONG)((double)frame_no * qpc_per_frame);
        }
    }
    if (htimer) CloseHandle(htimer);
    if (s->enc_thread) {
        InterlockedExchange(&s->enc_stop, 1);
        WakeAllConditionVariable(&s->enc_cv);
        WaitForSingleObject(s->enc_thread, 5000);
        CloseHandle(s->enc_thread);
        s->enc_thread = NULL;
    }

    bc_mf_video_flush(venc, emit_pkt_cb, s);
    {
        uint8_t tmp[256];
        size_t cl = bc_mf_video_copy_config(venc, tmp, sizeof(tmp));
        if (cl > 0) {
            AcquireSRWLockExclusive(&s->lock);
            memcpy(s->vcfg, tmp, cl);
            s->vcfg_len = cl;
            ReleaseSRWLockExclusive(&s->lock);
        }
    }
    for (uint32_t ti = 0; ti < s->tracks; ti++) {
        if (aencs[ti]) {
            bc_mf_aac_flush(aencs[ti], 2u + ti, emit_pkt_cb, s);
            bc_mf_aac_close(aencs[ti]);
        }
    }
    bc_mf_video_close(venc);
    if (enc_comp) bc_comp_destroy(enc_comp);
    if (ecam) bc_camera_close(ecam);
    if (dx) bc_dxgi_close(dx);
    free(nv12);
    free(pbuf);
    free(gbuf);
    free(sbuf);
    free(ecbuf);
    free(etbuf);
    CoUninitialize();
    return 0;
}

static BcSession *find_session_locked(uint64_t handle) {
    for (int i = 0; i < BC_MAX_SESSIONS; i++) {
        if (g_sessions[i] && g_sessions[i]->id == handle) return g_sessions[i];
    }
    return NULL;
}

int32_t bc_session_start(const BcSessionConfig *cfg, uint64_t *out_handle) {
    if (!cfg || !out_handle) return BC_ERR_NULL;
    BcSession *s = (BcSession *)calloc(1, sizeof(BcSession));
    if (!s) return BC_ERR_FAILED;
    s->cfg = *cfg;
    BcDisplayInfo disps[16];
    uint32_t dcnt = bc_cap_list_displays(disps, 16);
    s->disp = (cfg->display_index < dcnt) ? disps[cfg->display_index] : disps[0];
    uint32_t cw = cfg->crop_w >= 2 ? cfg->crop_w : s->disp.width;
    uint32_t ch = cfg->crop_h >= 2 ? cfg->crop_h : s->disp.height;
    uint32_t ow = (cfg->out_width >= 2 ? cfg->out_width : cw) & ~1u;
    uint32_t oh = (cfg->out_height >= 2 ? cfg->out_height : ch) & ~1u;
    s->out_w = ow >= 2 ? ow : 2;
    s->out_h = oh >= 2 ? oh : 2;
    s->fps = cfg->fps < 1 ? 30 : (cfg->fps > 60 ? 60 : cfg->fps);
    s->tracks = cfg->audio_tracks < 1 ? 1 : (cfg->audio_tracks > 4 ? 4 : cfg->audio_tracks);
    InitializeSRWLock(&s->lock);
    InitializeSRWLock(&s->scene_lock);
    InitializeSRWLock(&s->enc_lock);
    InitializeConditionVariable(&s->enc_cv);
    s->audio = bc_audio_engine_start(!cfg->preview_only);

    AcquireSRWLockExclusive(&g_sess_lock);
    int slot = -1;
    for (int i = 0; i < BC_MAX_SESSIONS; i++) {
        if (!g_sessions[i]) { slot = i; break; }
    }
    if (slot < 0) {
        ReleaseSRWLockExclusive(&g_sess_lock);
        bc_audio_engine_destroy(s->audio);
        free(s);
        return BC_ERR_FAILED;
    }
    s->id = g_next_sess_id++;
    g_sessions[slot] = s;
    ReleaseSRWLockExclusive(&g_sess_lock);

    s->worker = CreateThread(NULL, 0, session_worker, s, 0, NULL);
    *out_handle = s->id;
    return 0;
}

int32_t bc_session_stop(uint64_t handle) {
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    InterlockedExchange(&s->stop, 1);
    bc_audio_engine_stop(s->audio);
    HANDLE w = s->worker;
    s->worker = NULL;
    ReleaseSRWLockShared(&g_sess_lock);
    if (w) {
        WaitForSingleObject(w, 5000);
        CloseHandle(w);
    }
    return 0;
}

int32_t bc_session_destroy(uint64_t handle) {
    (void)bc_session_stop(handle);
    AcquireSRWLockExclusive(&g_sess_lock);
    BcSession *s = NULL;
    for (int i = 0; i < BC_MAX_SESSIONS; i++) {
        if (g_sessions[i] && g_sessions[i]->id == handle) {
            s = g_sessions[i];
            g_sessions[i] = NULL;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_sess_lock);
    if (!s) return BC_ERR_BAD_HANDLE;
    bc_audio_engine_destroy(s->audio);
    for (size_t i = 0; i < s->q_count; i++) {
        size_t idx = (s->q_head + i) % BC_MAX_PKT_Q;
        free(s->pkts[idx].data);
    }
    free(s->prev_buf);
    free(s->snap_buf);
    free(s);
    return 0;
}

int32_t bc_session_copy_video_config(uint64_t handle, uint8_t *out_ptr, size_t out_cap) {
    if (!out_ptr) return BC_ERR_NULL;
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    AcquireSRWLockShared(&s->lock);
    size_t n = s->vcfg_len < out_cap ? s->vcfg_len : out_cap;
    if (n > 0) memcpy(out_ptr, s->vcfg, n);
    ReleaseSRWLockShared(&s->lock);
    ReleaseSRWLockShared(&g_sess_lock);
    return (int32_t)n;
}

int32_t bc_session_pop_packet(uint64_t handle, BcPacketHeader *out_hdr, uint8_t *out_ptr, size_t out_cap) {
    if (!out_hdr || !out_ptr) return BC_ERR_NULL;
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    AcquireSRWLockExclusive(&s->lock);
    if (s->q_count == 0) {
        ReleaseSRWLockExclusive(&s->lock);
        ReleaseSRWLockShared(&g_sess_lock);
        return BC_ERR_EMPTY;
    }
    QueuedPkt q = s->pkts[s->q_head];
    s->pkts[s->q_head].data = NULL;
    s->q_head = (s->q_head + 1) % BC_MAX_PKT_Q;
    s->q_count--;
    ReleaseSRWLockExclusive(&s->lock);
    ReleaseSRWLockShared(&g_sess_lock);

    size_t n = q.hdr.payload_len < out_cap ? q.hdr.payload_len : out_cap;
    *out_hdr = q.hdr;
    out_hdr->payload_len = (uint32_t)n;
    if (n > 0 && q.data) memcpy(out_ptr, q.data, n);
    free(q.data);
    return 0;
}

int32_t bc_session_copy_snapshot(uint64_t handle, BcFrameInfo *out_info, uint8_t *out_ptr, size_t out_cap) {
    if (!out_info || !out_ptr) return BC_ERR_NULL;
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    AcquireSRWLockShared(&s->lock);
    const uint8_t *src = (s->snap_seq > 0 && s->snap_buf) ? s->snap_buf : s->prev_buf;
    uint32_t sw = (s->snap_seq > 0 && s->snap_buf) ? s->snap_w : s->prev_w;
    uint32_t sh = (s->snap_seq > 0 && s->snap_buf) ? s->snap_h : s->prev_h;
    uint64_t sseq = (s->snap_seq > 0 && s->snap_buf) ? s->snap_seq : s->prev_seq;
    if (sseq == 0 || !src) {
        ReleaseSRWLockShared(&s->lock);
        ReleaseSRWLockShared(&g_sess_lock);
        return BC_ERR_EMPTY;
    }
    size_t total = (size_t)sw * (size_t)sh * 4;
    size_t n = total < out_cap ? total : out_cap;
    out_info->width = sw;
    out_info->height = sh;
    out_info->byte_len = (uint32_t)n;
    out_info->seq = sseq;
    bc_bgra_to_rgba(src, n, out_ptr);
    ReleaseSRWLockShared(&s->lock);
    ReleaseSRWLockShared(&g_sess_lock);
    return 0;
}

int32_t bc_session_copy_preview(uint64_t handle, BcFrameInfo *out_info, uint8_t *out_ptr, size_t out_cap) {
    if (!out_info || !out_ptr) return BC_ERR_NULL;
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    AcquireSRWLockShared(&s->lock);
    if (s->prev_seq == 0 || !s->prev_buf || (out_info->seq != 0 && s->prev_seq == out_info->seq)) {
        ReleaseSRWLockShared(&s->lock);
        ReleaseSRWLockShared(&g_sess_lock);
        return BC_ERR_EMPTY;
    }
    size_t total = (size_t)s->prev_w * (size_t)s->prev_h * 4;
    size_t n = total < out_cap ? total : out_cap;
    out_info->width = s->prev_w;
    out_info->height = s->prev_h;
    out_info->byte_len = (uint32_t)n;
    out_info->seq = s->prev_seq;
    memcpy(out_ptr, s->prev_buf, n);
    ReleaseSRWLockShared(&s->lock);
    ReleaseSRWLockShared(&g_sess_lock);
    return 0;
}

int32_t bc_session_set_audio_channel(uint64_t handle, uint32_t channel, const BcAudioChannelConfig *cfg) {
    if (!cfg) return BC_ERR_NULL;
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    bc_audio_engine_set_channel(s->audio, channel, cfg);
    ReleaseSRWLockShared(&g_sess_lock);
    return 0;
}

int32_t bc_session_audio_meters(uint64_t handle, BcAudioMeters *out) {
    if (!out) return BC_ERR_NULL;
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    bc_audio_engine_meters(s->audio, out);
    ReleaseSRWLockShared(&g_sess_lock);
    return 0;
}

int32_t bc_session_set_scene(uint64_t handle, const BcSceneLayer *layers, size_t count) {
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    AcquireSRWLockExclusive(&s->scene_lock);
    uint32_t n = (uint32_t)(count > 16 ? 16 : count);
    if (layers && n > 0) {
        memcpy(s->scene_layers, layers, (size_t)n * sizeof(BcSceneLayer));
    }
    s->scene_count = n;
    s->scene_explicit = true;
    s->scene_ver++;
    ReleaseSRWLockExclusive(&s->scene_lock);
    ReleaseSRWLockShared(&g_sess_lock);
    return 0;
}

int32_t bc_session_set_transition(uint64_t handle, uint32_t kind, uint32_t duration_ms) {
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    AcquireSRWLockExclusive(&s->scene_lock);
    s->transition_kind = kind;
    s->transition_ms = duration_ms > 3000u ? 3000u : duration_ms;
    s->transition_start_ms = GetTickCount64();
    s->transition_ver++;
    ReleaseSRWLockExclusive(&s->scene_lock);
    ReleaseSRWLockShared(&g_sess_lock);
    return 0;
}

int32_t bc_session_force_keyframe(uint64_t handle) {
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    InterlockedExchange(&s->force_keyframe_req, 1);
    ReleaseSRWLockShared(&g_sess_lock);
    return 0;
}

int32_t bc_session_attach_rtmp_slot(uint64_t handle, uint32_t slot, uint64_t rtmp_handle) {
    if (slot >= 4) return BC_ERR_FAILED;
    AcquireSRWLockShared(&g_sess_lock);
    BcSession *s = find_session_locked(handle);
    if (!s) { ReleaseSRWLockShared(&g_sess_lock); return BC_ERR_BAD_HANDLE; }
    InterlockedExchange64(&s->rtmp_handles[slot], (LONGLONG)rtmp_handle);
    if (rtmp_handle != 0) InterlockedExchange(&s->force_keyframe_req, 1);
    uint8_t tmp[256];
    size_t cl = 0;
    if (rtmp_handle != 0) {
        AcquireSRWLockShared(&s->lock);
        cl = s->vcfg_len;
        if (cl > 0) memcpy(tmp, s->vcfg, cl);
        ReleaseSRWLockShared(&s->lock);
    }
    ReleaseSRWLockShared(&g_sess_lock);
    if (rtmp_handle != 0 && cl > 0) {
        (void)bc_rtmp_set_video_config(rtmp_handle, tmp, cl);
    }
    return 0;
}

int32_t bc_session_attach_rtmp(uint64_t handle, uint64_t rtmp_handle) {
    return bc_session_attach_rtmp_slot(handle, 0, rtmp_handle);
}
