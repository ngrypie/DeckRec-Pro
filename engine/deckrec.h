/* DeckRec Pro — Zero-copy DRM/EGL/VAAPI capture engine shared definitions. */
#ifndef DECKREC_H
#define DECKREC_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <pthread.h>
#include <drm_mode.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DECKREC_MAX_PLANES 8
#define DECKREC_MAX_DMABUF_PLANES 4

#ifndef DRM_MODE_ROTATE_0
#define DRM_MODE_ROTATE_0 (1 << 0)
#endif
#ifndef DRM_MODE_ROTATE_90
#define DRM_MODE_ROTATE_90 (1 << 1)
#endif
#ifndef DRM_MODE_ROTATE_180
#define DRM_MODE_ROTATE_180 (1 << 2)
#endif
#ifndef DRM_MODE_ROTATE_270
#define DRM_MODE_ROTATE_270 (1 << 3)
#endif
#ifndef DRM_MODE_ROTATE_MASK
#define DRM_MODE_ROTATE_MASK (DRM_MODE_ROTATE_0 | DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_180 | DRM_MODE_ROTATE_270)
#endif
#ifndef DRM_MODE_REFLECT_X
#define DRM_MODE_REFLECT_X (1 << 4)
#endif
#ifndef DRM_MODE_REFLECT_Y
#define DRM_MODE_REFLECT_Y (1 << 5)
#endif
#ifndef DRM_MODE_CONNECTOR_WRITEBACK
#define DRM_MODE_CONNECTOR_WRITEBACK 18
#endif

typedef enum {
    RES_NATIVE = 0,
    RES_1080P_FIT,
    RES_1080P_CROP,
    RES_1080P_STRETCH,
    RES_1200P,
} ResMode;

typedef enum {
    PROF_BALANCED_MP4 = 0,
    PROF_HIGH_QUALITY_MP4,
    PROF_MASTER_ULTRA,
} ProfileMode;

typedef enum {
    ROT_AUTO = -1,
    ROT_0 = 0,
    ROT_90 = 1,
    ROT_180 = 2,
    ROT_270 = 3,
} RotationMode;

/* Display transform needed to make captured buffer upright for viewer. */
typedef enum {
    XFORM_NONE = 0,
    XFORM_ROT_90_CW = 1,
    XFORM_180 = 2,
    XFORM_ROT_270_CW = 3,
} XformMode;

typedef enum {
    MUX_TRACK_VIDEO = 0,
    MUX_TRACK_AUDIO = 1,
    MUX_TRACK_MIC = 2,
} MuxTrackKind;

typedef struct {
    int fds[DECKREC_MAX_DMABUF_PLANES];
    uint32_t offsets[DECKREC_MAX_DMABUF_PLANES];
    uint32_t pitches[DECKREC_MAX_DMABUF_PLANES];
    uint64_t modifiers[DECKREC_MAX_DMABUF_PLANES];
    int num_planes;
    uint32_t fourcc;
    uint32_t fb_w;
    uint32_t fb_h;
    float src_x, src_y, src_w, src_h;     /* normalized [0..1] in FB space */
    float crtc_x, crtc_y, crtc_w, crtc_h; /* normalized [0..1] in CRTC space */
    uint64_t zpos;
    uint64_t plane_rotation;              /* DRM_MODE_ROTATE_* / REFLECT_* bitmask */
    int plane_type;   /* 1=PRIMARY, 0=OVERLAY, 2=CURSOR */
    bool is_opaque;   /* PRIMARY is opaque; overlays/cursor use premultiplied alpha */
} CapturedPlane;

typedef struct {
    uint32_t crtc_w;
    uint32_t crtc_h;
    uint32_t vrefresh;
    int panel_orientation; /* DRM_MODE_PANEL_ORIENTATION_* (0..3) */
    char display_name[32];
    int is_external;
    int num_planes;
    CapturedPlane planes[DECKREC_MAX_PLANES];
} CapturedFrame;

typedef struct {
    const char *output_path;
    const char *status_file;
    const char *replay_dir;
    ResMode res_mode;
    ProfileMode profile;
    RotationMode rotation;
    int fallback_rotation;
    int probe_only;
    int print_capabilities;
    int selftest_plane_rot;
    int fps;
    int include_overlays;
    int include_cursor;
    int audio_system;
    int audio_mic;
    float mic_gain;
    int separate_audio_tracks;
    int replay_sec;
    int selftest;
    double selftest_sec;
} DeckRecConfig;

/* Thread-safe muxer sink (supports both continuous file and rolling MP4 replay segments). */
typedef struct MuxSink MuxSink;
int deckrec_mux_write_packet(MuxSink *sink, MuxTrackKind track, AVPacket *pkt, AVRational src_tb);

/* DRM / KMS multi-plane capture */
typedef struct DrmCapture DrmCapture;
DrmCapture *drm_capture_open(void);
void drm_capture_close(DrmCapture *cap);
int drm_capture_probe(DrmCapture *cap, uint32_t *out_crtc_w, uint32_t *out_crtc_h,
                      uint32_t *out_vrefresh, int *out_orientation,
                      char *out_name, size_t name_sz, int *out_is_external);
int drm_capture_render_node(DrmCapture *cap, char *buf, size_t buf_sz);
const char *drm_capture_card_path(DrmCapture *cap);
int drm_capture_grab(DrmCapture *cap, int include_overlays, int include_cursor,
                     CapturedFrame *out_frame);
void drm_capture_release_frame(CapturedFrame *frame);

/* GLES2 / GBM / VAAPI VPP zero-copy compositor & scaler */
typedef struct GlVaapiPipeline GlVaapiPipeline;
GlVaapiPipeline *gl_vaapi_create(AVBufferRef *va_hw_dev, const char *render_node,
                                 int out_w, int out_h,
                                 ResMode res_mode, RotationMode rot_override,
                                 int fallback_rotation, int selftest_plane_rot);
void gl_vaapi_destroy(GlVaapiPipeline *pipe);
int gl_vaapi_render_and_convert(GlVaapiPipeline *pipe,
                                const CapturedFrame *frame,
                                int selftest,
                                int include_overlays,
                                uint64_t frame_idx,
                                AVFrame *dst_nv12_vaapi);

/* Audio capture & encoding thread */
typedef struct AudioCapture AudioCapture;
AudioCapture *audio_capture_start(MuxSink *mux_sink,
                                  AVCodecContext *audio_enc,
                                  AVCodecContext *mic_enc,
                                  int64_t start_mono_ns,
                                  int capture_system,
                                  int capture_mic,
                                  float mic_gain,
                                  int separate_audio_tracks,
                                  int selftest_tone);
void audio_capture_stop_and_flush(AudioCapture *ac);

/* Helper shared timing/status */
uint64_t deckrec_mono_ns(void);
XformMode deckrec_resolve_xform(int drm_panel_orientation, RotationMode override_mode, int fallback_deg);
int deckrec_xform_to_deg(XformMode xf);
void deckrec_compute_output_dims(uint32_t crtc_w, uint32_t crtc_h, XformMode xform,
                                 ResMode mode, int *out_w, int *out_h);

#ifdef __cplusplus
}
#endif

#endif /* DECKREC_H */
