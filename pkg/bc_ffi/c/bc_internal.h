#ifndef BC_INTERNAL_H
#define BC_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#define BC_ABI_VERSION 1u
#define BC_ERR_NULL (-1)
#define BC_ERR_BAD_HANDLE (-2)
#define BC_ERR_FAILED (-3)
#define BC_ERR_EMPTY 1

typedef struct BcVersion {
    uint32_t abi;
    uint32_t major;
    uint32_t minor;
    uint32_t patch;
} BcVersion;

typedef struct BcCapabilities {
    bool has_d3d11;
    bool has_wgc;
    bool has_dxgi_dup;
    bool has_nvenc;
    bool has_qsv;
    bool has_amf;
    bool has_wasapi_process_loopback;
    bool reserved;
} BcCapabilities;

typedef struct BcSessionConfig {
    uint32_t display_index;
    uint32_t fps;
    uint32_t out_width;
    uint32_t out_height;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t crop_w;
    uint32_t crop_h;
    uint32_t codec;
    uint32_t bitrate_bps;
    uint32_t audio_tracks;
    uint32_t preview_fps;
    bool webcam_overlay;
    bool preview_only;
} BcSessionConfig;

typedef struct BcPacketHeader {
    uint32_t track_id;
    uint64_t dts;
    uint32_t duration;
    uint32_t payload_len;
    bool keyframe;
} BcPacketHeader;

typedef struct BcFrameInfo {
    uint32_t width;
    uint32_t height;
    uint32_t byte_len;
    uint64_t seq;
} BcFrameInfo;

typedef struct BcAudioMeters {
    float sys_peak_l_db;
    float sys_peak_r_db;
    float sys_rms_l_db;
    float sys_rms_r_db;
    float mic_peak_l_db;
    float mic_peak_r_db;
    float mic_rms_l_db;
    float mic_rms_r_db;
    float sys_comp_reduction_db;
    float mic_comp_reduction_db;
    bool sys_gate_open;
    bool mic_gate_open;
} BcAudioMeters;

typedef struct BcAudioChannelConfig {
    float gain_db;
    float gate_open_db;
    float gate_close_db;
    float comp_threshold_db;
    float comp_ratio;
    float comp_makeup_db;
    uint32_t monitor_mode;
    uint32_t process_pid;
    bool muted;
    bool rnnoise;
    bool gate_enabled;
    bool comp_enabled;
    bool ducking_enabled;
    bool include_process_tree;
} BcAudioChannelConfig;

typedef struct BcTelemetry {
    uint64_t disk_free_mb;
    uint32_t cpu_tenths_pct;
    uint32_t gpu_tenths_pct;
    uint32_t ram_mb;
} BcTelemetry;

typedef struct BcRtmpStatus {
    uint32_t state;
    uint32_t kbps;
    uint64_t dropped_frames;
    uint64_t bytes_sent;
} BcRtmpStatus;

typedef struct BcDisplayInfo {
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    bool primary;
    char label[128];
} BcDisplayInfo;

typedef struct BcSceneLayer {
    uint32_t kind;
    uint32_t source_index;
    float x;
    float y;
    float w;
    float h;
    float crop_l;
    float crop_t;
    float crop_r;
    float crop_b;
    float opacity;
    uint32_t font_size;
    uint32_t color_rgba;
    bool visible;
    bool cursor;
    bool flip_h;
    float blur_strength;
    float corner_radius;
    float border_width;
    uint32_t border_rgba;
    uint8_t text[512];
} BcSceneLayer;

typedef struct BcDxgiCap BcDxgiCap;
typedef struct BcCamera BcCamera;
typedef struct BcCompositor BcCompositor;
typedef struct BcAudioEngine BcAudioEngine;
typedef struct BcVideoEncoder BcVideoEncoder;
typedef struct BcAacEncoder BcAacEncoder;

typedef struct BcEncodedPacket {
    uint32_t track_id;
    uint64_t dts;
    uint32_t duration;
    bool keyframe;
    uint8_t *data;
    size_t len;
} BcEncodedPacket;

typedef void (*BcPacketEmitFn)(void *ctx, const BcEncodedPacket *pkt);

void bc_set_last_error(const char *msg);

bool bc_hotkeys_register(uint32_t id, uint32_t vk, uint32_t mods);
void bc_hotkeys_unregister_all(void);
uint32_t bc_hotkeys_poll(void);
void bc_hotkeys_shutdown(void);
bool bc_hotkeys_key_down(uint32_t vk);
bool bc_hotkeys_capture_poll(uint32_t *out_vk, uint32_t *out_mods);

bool bc_tray_init(void);
uint32_t bc_tray_poll(void);
bool bc_tray_notify(const uint8_t *title_ptr, size_t title_len, const uint8_t *body_ptr, size_t body_len, bool is_error);
bool bc_tray_set_window_visible(bool visible);
void bc_tray_shutdown(void);

int32_t bc_tls_connect_raw(const char *host, uint16_t port, uint64_t *out_handle);
int32_t bc_tls_write_all(uint64_t handle, const uint8_t *data, size_t len);
int32_t bc_tls_read_exact(uint64_t handle, uint8_t *out, size_t len);
void bc_tls_try_drain(uint64_t handle);
void bc_tls_poll_drain(uint64_t handle);
int32_t bc_tls_close(uint64_t handle);

int32_t bc_rtmp_set_video_config(uint64_t handle, const uint8_t *ptr, size_t len);
int32_t bc_rtmp_set_delay(uint64_t handle, uint32_t delay_secs);
int32_t bc_rtmp_push_packet(uint64_t handle, uint32_t track_id, uint32_t dts_ms, bool keyframe, const uint8_t *ptr, size_t len);

bool bc_cap_probe_d3d11(void);
uint32_t bc_cap_list_displays(BcDisplayInfo *out, uint32_t max_count);
BcDxgiCap *bc_dxgi_open(uint32_t display_index, uint32_t out_w, uint32_t out_h, uint32_t prev_w, uint32_t prev_h, bool need_nv12);
void bc_dxgi_close(BcDxgiCap *cap);
void *bc_dxgi_device(BcDxgiCap *cap);
int bc_dxgi_capture_preview_bgra(BcDxgiCap *cap, uint32_t timeout_ms, uint8_t **buf, size_t *cap_bytes, uint32_t *out_w, uint32_t *out_h);
int bc_dxgi_capture_nv12_gpu(
    BcDxgiCap *cap,
    uint32_t timeout_ms,
    RECT crop,
    bool want_preview,
    void **out_nv12_tex,
    uint8_t **prev_buf,
    size_t *prev_cap,
    bool *preview_updated
);
int bc_dxgi_capture_nv12_and_preview(
    BcDxgiCap *cap,
    uint32_t timeout_ms,
    RECT crop,
    bool want_preview,
    uint8_t **nv12_buf,
    size_t *nv12_cap,
    uint8_t **prev_buf,
    size_t *prev_cap,
    bool *preview_updated
);
bool bc_gdi_capture_bgra(int32_t x, int32_t y, uint32_t w, uint32_t h, uint8_t **buf, size_t *cap_bytes);
uint64_t bc_source_window_hwnd(uint32_t index);
bool bc_win_capture_bgra(uint64_t hwnd_u64, uint8_t **buf, size_t *cap_bytes, uint32_t *out_w, uint32_t *out_h);
bool bc_render_text_bgra(const char *utf8, uint32_t font_px, uint32_t font_idx, uint32_t color_rgba, uint8_t **buf, size_t *cap_bytes, uint32_t *out_w, uint32_t *out_h);
bool bc_load_image_bgra(const char *utf8_path, uint8_t **buf, size_t *cap_bytes, uint32_t *out_w, uint32_t *out_h);
uint32_t bc_camera_count(void);
uint32_t bc_camera_name(uint32_t index, uint8_t *out_ptr, size_t out_cap);
BcCamera *bc_camera_open(uint32_t index);
bool bc_camera_read_latest(BcCamera *cam, uint8_t **buf, size_t *cap_bytes, uint32_t *out_w, uint32_t *out_h);
void bc_camera_close(BcCamera *cam);
void bc_scale_pitched_bgra_box(const uint8_t *src, uint32_t sw, uint32_t sh, size_t pitch, uint32_t dw, uint32_t dh, uint8_t *dst);
void bc_bgra_to_rgba(const uint8_t *bgra, size_t byte_len, uint8_t *rgba);
void bc_bgra_to_nv12(const uint8_t *bgra, uint32_t w, uint32_t h, uint8_t *nv12);

bool bc_audio_probe_wasapi(void);
BcAudioEngine *bc_audio_engine_start(bool record_enabled);
void bc_audio_engine_stop(BcAudioEngine *eng);
void bc_audio_engine_destroy(BcAudioEngine *eng);
void bc_audio_engine_set_channel(BcAudioEngine *eng, uint32_t ch, const BcAudioChannelConfig *cfg);
void bc_audio_engine_meters(BcAudioEngine *eng, BcAudioMeters *out);
size_t bc_audio_engine_available(BcAudioEngine *eng, uint32_t track_index);
void bc_audio_engine_pop_track_1024(BcAudioEngine *eng, uint32_t track_index, int16_t *dst_i16_2048);
bool bc_audio_engine_try_pop_track_1024(BcAudioEngine *eng, uint32_t track_index, int16_t *dst_i16_2048);

bool bc_mf_probe_hw_h264(void);
uint32_t bc_encoder_count(uint32_t codec);
uint32_t bc_encoder_name(uint32_t codec, uint32_t index, uint8_t *out_ptr, size_t out_cap);
BcVideoEncoder *bc_mf_video_open(uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_bps, uint32_t codec, void *d3d_device);
void bc_mf_video_close(BcVideoEncoder *enc);
bool bc_mf_video_is_d3d11(BcVideoEncoder *enc);
void bc_mf_video_force_keyframe(BcVideoEncoder *enc);
bool bc_mf_video_encode_d3d11(BcVideoEncoder *enc, void *d3d_tex, BcPacketEmitFn emit, void *ctx);
bool bc_mf_video_encode_nv12(BcVideoEncoder *enc, const uint8_t *nv12, size_t nv12_len, BcPacketEmitFn emit, void *ctx);
bool bc_mf_video_flush(BcVideoEncoder *enc, BcPacketEmitFn emit, void *ctx);
size_t bc_mf_video_copy_config(BcVideoEncoder *enc, uint8_t *out, size_t cap);

BcCompositor *bc_comp_create(void *d3d_device, uint32_t width, uint32_t height);
void bc_comp_destroy(BcCompositor *c);
void bc_comp_begin(BcCompositor *c, uint32_t slot);
void bc_comp_draw_bgra(BcCompositor *c, const uint8_t *bgra, uint32_t sw, uint32_t sh, float x, float y, float w, float h, float cl, float ct, float cr, float cb, float opacity, float blur_strength, bool flip_h, float radius, float border_w, uint32_t border_rgba);
bool bc_comp_transition_read_bgra(BcCompositor *c, uint32_t from_slot, uint32_t to_slot, uint32_t out_slot, uint32_t kind, float t, uint8_t **out_buf, size_t *out_cap);

BcAacEncoder *bc_mf_aac_open(uint32_t bitrate_bps);
void bc_mf_aac_close(BcAacEncoder *enc);
bool bc_mf_aac_encode_i16(BcAacEncoder *enc, uint32_t track_id, const int16_t *pcm_2048, BcPacketEmitFn emit, void *ctx);
bool bc_mf_aac_flush(BcAacEncoder *enc, uint32_t track_id, BcPacketEmitFn emit, void *ctx);

uint32_t bc_os_pick_folder(uint8_t *out_ptr, size_t out_cap);
uint32_t bc_os_videos_dir(uint8_t *out_ptr, size_t out_cap);
bool bc_tiktok_login_start(const uint8_t *profile_ptr, size_t profile_len);
uint32_t bc_tiktok_login_poll(uint32_t *out_state, uint8_t *out_buf, size_t out_cap);
void bc_tiktok_login_cancel(void);
bool bc_tiktok_room_create(const uint8_t *title_ptr, size_t title_len, uint8_t *out_url, size_t out_url_cap, uint8_t *out_key, size_t out_key_cap);
bool bc_tiktok_room_finish(void);
bool bc_browser_set_target(const uint8_t *url_ptr, size_t url_len, uint32_t width, uint32_t height);
void bc_browser_stop(void);
uint32_t bc_browser_frame_seq(void);
bool bc_browser_copy_bgra(uint8_t **out_buf, size_t *out_cap, uint32_t *out_w, uint32_t *out_h);
bool bc_shell_set_capture_excluded(bool excluded);

#endif
