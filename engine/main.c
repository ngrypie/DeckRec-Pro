/* DeckRec Pro — Main capture, VAAPI encode, muxing (continuous & replay ring), and telemetry loop. */
#define _GNU_SOURCE
#include "deckrec.h"

#include <errno.h>
#include <getopt.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_REPLAY_SEGS 128

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_dump_replay = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void on_replay_signal(int sig) {
    (void)sig;
    g_dump_replay = 1;
}

uint64_t deckrec_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static ResMode parse_res_mode(const char *s) {
    if (!s || strcmp(s, "native") == 0) return RES_NATIVE;
    if (strcmp(s, "1080p_fit") == 0) return RES_1080P_FIT;
    if (strcmp(s, "1080p_crop") == 0) return RES_1080P_CROP;
    if (strcmp(s, "1080p_stretch") == 0) return RES_1080P_STRETCH;
    if (strcmp(s, "1200p") == 0) return RES_1200P;
    return RES_NATIVE;
}

static ProfileMode parse_profile(const char *s) {
    if (!s || strcmp(s, "balanced_mp4") == 0) return PROF_BALANCED_MP4;
    if (strcmp(s, "high_quality_mp4") == 0) return PROF_HIGH_QUALITY_MP4;
    if (strcmp(s, "master_ultra") == 0) return PROF_MASTER_ULTRA;
    return PROF_BALANCED_MP4;
}

static RotationMode parse_rotation(const char *s) {
    if (!s || strcmp(s, "auto") == 0) return ROT_AUTO;
    if (strcmp(s, "0") == 0) return ROT_0;
    if (strcmp(s, "90") == 0) return ROT_90;
    if (strcmp(s, "180") == 0) return ROT_180;
    if (strcmp(s, "270") == 0) return ROT_270;
    return ROT_AUTO;
}

static int parse_fps(const char *s) {
    int f = s ? atoi(s) : 60;
    if (f == 30 || f == 40 || f == 45 || f == 60 || f == 90) return f;
    return 60;
}

static int parse_replay_sec(const char *s) {
    int r = s ? atoi(s) : 0;
    if (r == 30 || r == 60 || r == 120) return r;
    return 0;
}

struct MuxSink {
    pthread_mutex_t mu;
    AVFormatContext *fmt_ctx;
    AVStream *vstream;
    AVStream *astream;
    AVStream *mstream;
    AVCodecContext *venc;
    AVCodecContext *aenc;
    AVCodecContext *menc;
    const char *fmt_name;
    int fps;

    /* Replay ring buffer fields (only active when replay_sec > 0) */
    int replay_sec;
    const char *replay_dir;
    uint64_t seg_counter;
    uint64_t seg_started_ns;
    char current_seg_path[1024];
    char completed_segs[MAX_REPLAY_SEGS][1024];
    int completed_count;
    int max_keep_segs;

    bool has_base[3];
    int64_t base_pts[3];
    int64_t total_written_bytes;
};

static int mux_sink_open_file_locked(MuxSink *sink, const char *path) {
    AVFormatContext *fc = NULL;
    if (avformat_alloc_output_context2(&fc, NULL, sink->fmt_name, path) < 0 || !fc) {
        return -1;
    }

    AVStream *vs = avformat_new_stream(fc, NULL);
    if (!vs || avcodec_parameters_from_context(vs->codecpar, sink->venc) < 0) {
        avformat_free_context(fc);
        return -1;
    }
    vs->time_base = (AVRational){1, 90000};
    vs->avg_frame_rate = (AVRational){sink->fps, 1};

    AVStream *as = NULL;
    if (sink->aenc) {
        as = avformat_new_stream(fc, NULL);
        if (!as || avcodec_parameters_from_context(as->codecpar, sink->aenc) < 0) {
            avformat_free_context(fc);
            return -1;
        }
        as->time_base = (AVRational){1, 48000};
    }

    AVStream *ms = NULL;
    if (sink->menc) {
        ms = avformat_new_stream(fc, NULL);
        if (!ms || avcodec_parameters_from_context(ms->codecpar, sink->menc) < 0) {
            avformat_free_context(fc);
            return -1;
        }
        ms->time_base = (AVRational){1, 48000};
    }

    if (!(fc->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&fc->pb, path, AVIO_FLAG_WRITE) < 0) {
            avformat_free_context(fc);
            return -1;
        }
    }

    AVDictionary *mux_opts = NULL;
    if (strcmp(sink->fmt_name, "mp4") == 0) {
        av_dict_set(&mux_opts, "movflags", "frag_keyframe+empty_moov+default_base_moof", 0);
    }
    if (avformat_write_header(fc, &mux_opts) < 0) {
        av_dict_free(&mux_opts);
        if (!(fc->oformat->flags & AVFMT_NOFILE) && fc->pb) avio_closep(&fc->pb);
        avformat_free_context(fc);
        return -1;
    }
    av_dict_free(&mux_opts);

    sink->fmt_ctx = fc;
    sink->vstream = vs;
    sink->astream = as;
    sink->mstream = ms;
    sink->has_base[0] = sink->has_base[1] = sink->has_base[2] = false;
    sink->base_pts[0] = sink->base_pts[1] = sink->base_pts[2] = 0;
    sink->seg_started_ns = deckrec_mono_ns();
    snprintf(sink->current_seg_path, sizeof(sink->current_seg_path), "%s", path);
    return 0;
}

static void mux_sink_close_current_locked(MuxSink *sink, bool record_completed) {
    if (!sink->fmt_ctx) return;
    int64_t sz = sink->fmt_ctx->pb ? avio_size(sink->fmt_ctx->pb) : 0;
    if (sz > 0) sink->total_written_bytes += sz;
    av_write_trailer(sink->fmt_ctx);
    if (!(sink->fmt_ctx->oformat->flags & AVFMT_NOFILE) && sink->fmt_ctx->pb) {
        avio_closep(&sink->fmt_ctx->pb);
    }
    avformat_free_context(sink->fmt_ctx);
    sink->fmt_ctx = NULL;
    sink->vstream = NULL;
    sink->astream = NULL;
    sink->mstream = NULL;

    if (record_completed && sink->replay_sec > 0 && sink->current_seg_path[0]) {
        if (sink->completed_count < MAX_REPLAY_SEGS) {
            snprintf(sink->completed_segs[sink->completed_count],
                     sizeof(sink->completed_segs[0]), "%s", sink->current_seg_path);
            sink->completed_count++;
        } else {
            unlink(sink->completed_segs[0]);
            memmove(sink->completed_segs[0], sink->completed_segs[1],
                    sizeof(sink->completed_segs[0]) * (MAX_REPLAY_SEGS - 1));
            snprintf(sink->completed_segs[MAX_REPLAY_SEGS - 1],
                     sizeof(sink->completed_segs[0]), "%s", sink->current_seg_path);
        }
        while (sink->completed_count > sink->max_keep_segs) {
            unlink(sink->completed_segs[0]);
            memmove(sink->completed_segs[0], sink->completed_segs[1],
                    sizeof(sink->completed_segs[0]) * (size_t)(sink->completed_count - 1));
            sink->completed_count--;
        }
    }
}

static void mux_sink_dump_replay_manifest_locked(MuxSink *sink) {
    if (sink->replay_sec <= 0 || !sink->replay_dir || sink->completed_count <= 0) return;
    char tmp_manifest[1024];
    char final_manifest[1024];
    snprintf(tmp_manifest, sizeof(tmp_manifest), "%s/replay_concat.txt.tmp", sink->replay_dir);
    snprintf(final_manifest, sizeof(final_manifest), "%s/replay_concat.txt", sink->replay_dir);
    FILE *fp = fopen(tmp_manifest, "w");
    if (!fp) return;
    int want = sink->replay_sec / 2;
    if (want < 1) want = 1;
    int start_idx = (sink->completed_count > want) ? (sink->completed_count - want) : 0;
    for (int i = start_idx; i < sink->completed_count; i++) {
        fprintf(fp, "file '%s'\n", sink->completed_segs[i]);
    }
    fclose(fp);
    rename(tmp_manifest, final_manifest);
}

static void mux_sink_maybe_rotate_locked(MuxSink *sink, const AVPacket *vpkt) {
    if (sink->replay_sec <= 0 || !sink->replay_dir) return;
    if (!(vpkt->flags & AV_PKT_FLAG_KEY)) return;
    uint64_t age_ns = deckrec_mono_ns() - sink->seg_started_ns;
    if (age_ns < 2000000000ULL) return; /* 2.0 s minimum segment duration */

    mux_sink_close_current_locked(sink, true);
    if (g_dump_replay) {
        mux_sink_dump_replay_manifest_locked(sink);
        g_dump_replay = 0;
    }

    char next_path[1024];
    sink->seg_counter++;
    snprintf(next_path, sizeof(next_path), "%s/seg_%06llu.mp4",
             sink->replay_dir, (unsigned long long)sink->seg_counter);
    mux_sink_open_file_locked(sink, next_path);
}

int deckrec_mux_write_packet(MuxSink *sink, MuxTrackKind track, AVPacket *pkt, AVRational src_tb) {
    pthread_mutex_lock(&sink->mu);

    if (track == MUX_TRACK_VIDEO && sink->replay_sec > 0) {
        mux_sink_maybe_rotate_locked(sink, pkt);
    }

    if (!sink->fmt_ctx) {
        pthread_mutex_unlock(&sink->mu);
        return -1;
    }

    AVStream *st = NULL;
    int t_idx = (int)track;
    if (track == MUX_TRACK_VIDEO) st = sink->vstream;
    else if (track == MUX_TRACK_AUDIO) st = sink->astream;
    else if (track == MUX_TRACK_MIC) st = sink->mstream;

    if (!st) {
        pthread_mutex_unlock(&sink->mu);
        return 0;
    }

    if (sink->replay_sec > 0) {
        if (!sink->has_base[t_idx] && pkt->pts != AV_NOPTS_VALUE) {
            sink->has_base[t_idx] = true;
            sink->base_pts[t_idx] = pkt->pts;
        }
        if (sink->has_base[t_idx]) {
            if (pkt->pts != AV_NOPTS_VALUE) {
                pkt->pts -= sink->base_pts[t_idx];
                if (pkt->pts < 0) pkt->pts = 0;
            }
            if (pkt->dts != AV_NOPTS_VALUE) {
                pkt->dts -= sink->base_pts[t_idx];
                if (pkt->dts < 0) pkt->dts = 0;
            }
        }
    }

    av_packet_rescale_ts(pkt, src_tb, st->time_base);
    pkt->stream_index = st->index;
    int wret = av_interleaved_write_frame(sink->fmt_ctx, pkt);
    pthread_mutex_unlock(&sink->mu);
    return wret;
}

static int64_t mux_sink_current_bytes(MuxSink *sink) {
    pthread_mutex_lock(&sink->mu);
    int64_t cur = (sink->fmt_ctx && sink->fmt_ctx->pb) ? avio_size(sink->fmt_ctx->pb) : 0;
    int64_t total = (sink->replay_sec > 0) ? (sink->total_written_bytes + cur) : cur;
    pthread_mutex_unlock(&sink->mu);
    return total;
}

static void write_status_json(const char *status_file, uint64_t frames, double avg_fps,
                              int64_t bytes, double elapsed_sec, int w, int h,
                              const char *codec, int active_planes, uint64_t dropped,
                              const char *display_name, int detected_rotation) {
    if (!status_file || !status_file[0]) return;
    char tmp_path[1024];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", status_file, (int)getpid());
    FILE *fp = fopen(tmp_path, "w");
    if (!fp) return;
    fprintf(fp,
            "{\"frames\":%llu,\"fps\":%.1f,\"bytes\":%lld,\"elapsed_sec\":%.2f,"
            "\"width\":%d,\"height\":%d,\"codec\":\"%s\",\"active_planes\":%d,"
            "\"dropped_frames\":%llu,\"display\":\"%s\",\"detected_rotation\":%d}\n",
            (unsigned long long)frames, avg_fps, (long long)bytes, elapsed_sec,
            w, h, codec, active_planes, (unsigned long long)dropped,
            display_name ? display_name : "", detected_rotation);
    fclose(fp);
    rename(tmp_path, status_file);
}

static int init_vaapi_frames_ctx(AVBufferRef *hw_dev, AVCodecContext *enc_ctx, int w, int h) {
    AVBufferRef *frames_ref = av_hwframe_ctx_alloc(hw_dev);
    if (!frames_ref) return -1;
    AVHWFramesContext *fc = (AVHWFramesContext *)frames_ref->data;
    fc->format = AV_PIX_FMT_VAAPI;
    fc->sw_format = AV_PIX_FMT_NV12;
    fc->width = w;
    fc->height = h;
    fc->initial_pool_size = 8;
    if (av_hwframe_ctx_init(frames_ref) < 0) {
        av_buffer_unref(&frames_ref);
        return -1;
    }
    enc_ctx->hw_frames_ctx = frames_ref;
    return 0;
}

static AVCodecContext *create_audio_encoder(ProfileMode profile, bool global_header) {
    enum AVCodecID acodec_id = (profile == PROF_MASTER_ULTRA) ? AV_CODEC_ID_FLAC : AV_CODEC_ID_AAC;
    const AVCodec *acodec = avcodec_find_encoder(acodec_id);
    if (!acodec) return NULL;
    AVCodecContext *enc = avcodec_alloc_context3(acodec);
    if (!enc) return NULL;
    enc->sample_rate = 48000;
    av_channel_layout_default(&enc->ch_layout, 2);
    enc->time_base = (AVRational){1, 48000};
    if (acodec_id == AV_CODEC_ID_FLAC) {
        enc->sample_fmt = AV_SAMPLE_FMT_S16;
        enc->compression_level = 5;
    } else {
        enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
        enc->bit_rate = (profile == PROF_HIGH_QUALITY_MP4) ? 320000 : 256000;
    }
    if (global_header) {
        enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    if (avcodec_open2(enc, acodec, NULL) < 0) {
        avcodec_free_context(&enc);
        return NULL;
    }
    return enc;
}

static int drain_video_packets(AVCodecContext *enc, MuxSink *sink) {
    AVPacket *pkt = av_packet_alloc();
    if (!pkt) return AVERROR(ENOMEM);
    int ret = 0;
    while (ret >= 0) {
        ret = avcodec_receive_packet(enc, pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            ret = 0;
            break;
        }
        if (ret < 0) break;
        int wret = deckrec_mux_write_packet(sink, MUX_TRACK_VIDEO, pkt, enc->time_base);
        av_packet_unref(pkt);
        if (wret < 0) {
            ret = wret;
            break;
        }
    }
    av_packet_free(&pkt);
    return ret;
}

int main(int argc, char **argv) {
    DeckRecConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.res_mode = RES_NATIVE;
    cfg.profile = PROF_BALANCED_MP4;
    cfg.rotation = ROT_AUTO;
    cfg.fallback_rotation = 0;
    cfg.probe_only = 0;
    cfg.print_capabilities = 0;
    cfg.selftest_plane_rot = 0;
    cfg.fps = 60;
    cfg.include_overlays = 1;
    cfg.include_cursor = 0;
    cfg.audio_system = 1;
    cfg.audio_mic = 0;
    cfg.mic_gain = 0.9f;
    cfg.separate_audio_tracks = 0;
    cfg.replay_sec = 0;
    cfg.selftest = 0;
    cfg.selftest_sec = 3.0;

    static const struct option opts[] = {
        {"output", required_argument, NULL, 'o'},
        {"res-mode", required_argument, NULL, 'r'},
        {"fps", required_argument, NULL, 'f'},
        {"profile", required_argument, NULL, 'p'},
        {"include-overlays", required_argument, NULL, 'v'},
        {"include-cursor", required_argument, NULL, 'c'},
        {"audio", required_argument, NULL, 'a'},
        {"mic", required_argument, NULL, 'm'},
        {"mic-gain", required_argument, NULL, 'G'},
        {"separate-audio-tracks", required_argument, NULL, 'A'},
        {"replay-sec", required_argument, NULL, 'B'},
        {"replay-dir", required_argument, NULL, 'D'},
        {"capabilities", no_argument, NULL, 'C'},
        {"rotation", required_argument, NULL, 'R'},
        {"fallback-rotation", required_argument, NULL, 'F'},
        {"probe", no_argument, NULL, 'P'},
        {"status-file", required_argument, NULL, 's'},
        {"selftest", no_argument, NULL, 't'},
        {"selftest-sec", required_argument, NULL, 'T'},
        {"selftest-plane-rot", required_argument, NULL, 'S'},
        {0, 0, 0, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "o:r:f:p:s:tPC", opts, NULL)) != -1) {
        switch (opt) {
        case 'o': cfg.output_path = optarg; break;
        case 'r': cfg.res_mode = parse_res_mode(optarg); break;
        case 'f': cfg.fps = parse_fps(optarg); break;
        case 'p': cfg.profile = parse_profile(optarg); break;
        case 'v': cfg.include_overlays = atoi(optarg) != 0; break;
        case 'c': cfg.include_cursor = atoi(optarg) != 0; break;
        case 'a': cfg.audio_system = atoi(optarg) != 0; break;
        case 'm': cfg.audio_mic = atoi(optarg) != 0; break;
        case 'G': {
            float g = strtof(optarg, NULL);
            if (g < 0.1f) g = 0.1f;
            if (g > 2.0f) g = 2.0f;
            cfg.mic_gain = g;
            break;
        }
        case 'A': cfg.separate_audio_tracks = atoi(optarg) != 0; break;
        case 'B': cfg.replay_sec = parse_replay_sec(optarg); break;
        case 'D': cfg.replay_dir = optarg; break;
        case 'C': cfg.print_capabilities = 1; break;
        case 'R': cfg.rotation = parse_rotation(optarg); break;
        case 'F': {
            int fb = atoi(optarg);
            cfg.fallback_rotation = (fb == 90 || fb == 180 || fb == 270) ? fb : 0;
            break;
        }
        case 'P': cfg.probe_only = 1; break;
        case 's': cfg.status_file = optarg; break;
        case 't': cfg.selftest = 1; break;
        case 'T': cfg.selftest_sec = atof(optarg); break;
        case 'S': cfg.selftest_plane_rot = (atoi(optarg) == 270) ? 270 : 0; break;
        default: break;
        }
    }

    if (cfg.print_capabilities) {
        printf("{\"version\":\"3.4.0\",\"fps_options\":[30,40,45,60,90],"
               "\"mic_gain\":true,\"separate_audio_tracks\":true,\"replay_buffer\":true}\n");
        return 0;
    }

    if (cfg.probe_only) {
        DrmCapture *pdrm = drm_capture_open();
        if (!pdrm) return 1;
        uint32_t pcw = 0, pch = 0, pvr = 60;
        int pori = 0, pext = 0;
        char pname[32] = "unknown";
        int rc = drm_capture_probe(pdrm, &pcw, &pch, &pvr, &pori, pname, sizeof(pname), &pext);
        drm_capture_close(pdrm);
        if (rc != 0) return 1;
        XformMode pxf = deckrec_resolve_xform(pori, cfg.rotation, cfg.fallback_rotation);
        int pw = 0, ph = 0;
        deckrec_compute_output_dims(pcw, pch, pxf, RES_NATIVE, &pw, &ph);
        printf("{\"display\":\"%s\",\"crtc_w\":%u,\"crtc_h\":%u,\"width\":%d,\"height\":%d,"
               "\"vrefresh\":%u,\"panel_orientation\":%d,\"detected_rotation\":%d,\"is_external\":%d}\n",
               pname, pcw, pch, pw, ph, pvr, pori, deckrec_xform_to_deg(pxf), pext);
        return 0;
    }

    if (!cfg.output_path) {
        fprintf(stderr, "Usage: %s --output <file> [--res-mode ...] [--fps 30|40|45|60|90] [--profile ...]\n", argv[0]);
        return 2;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGUSR1, on_replay_signal);

    DrmCapture *drm = NULL;
    uint32_t crtc_w = 800, crtc_h = 1280, vref = 60;
    int panel_orient = 3; /* default Steam Deck LCD RIGHT_UP */
    int is_external = 0;
    char display_name[32] = "selftest";

    if (!cfg.selftest) {
        drm = drm_capture_open();
        if (!drm) {
            fprintf(stderr, "[main] DRM open failed (needs root / CAP_SYS_ADMIN)\n");
            return 1;
        }
        if (drm_capture_probe(drm, &crtc_w, &crtc_h, &vref, &panel_orient,
                              display_name, sizeof(display_name), &is_external) != 0) {
            fprintf(stderr, "[main] no active DRM connector/CRTC found\n");
            drm_capture_close(drm);
            return 1;
        }
    }

    XformMode xf = deckrec_resolve_xform(panel_orient, cfg.rotation, cfg.fallback_rotation);
    int detected_rotation = deckrec_xform_to_deg(xf);
    int out_w = 0, out_h = 0;
    deckrec_compute_output_dims(crtc_w, crtc_h, xf, cfg.res_mode, &out_w, &out_h);

    /*
     * Resolve the VAAPI/GBM render node. On multi-GPU systems (e.g. Steam
     * Deck + eGPU) the scanout card and the default renderD128 can belong to
     * different GPUs; encoding must happen on the card that owns the captured
     * framebuffers, otherwise imported dma-bufs come out black. DECKREC_RENDER_NODE
     * allows an explicit override (also used in --selftest where no DRM card
     * is opened).
     */
    char render_node[64] = {0};
    const char *env_rnode = getenv("DECKREC_RENDER_NODE");
    if (env_rnode && env_rnode[0]) {
        snprintf(render_node, sizeof(render_node), "%s", env_rnode);
    } else if (drm && drm_capture_render_node(drm, render_node, sizeof(render_node)) == 0) {
        fprintf(stderr, "[main] using render node %s (scanout card %s)\n",
                render_node, drm_capture_card_path(drm));
    } else {
        snprintf(render_node, sizeof(render_node), "/dev/dri/renderD128");
        if (drm) {
            fprintf(stderr,
                    "[main] warning: could not resolve render node for %s, "
                    "falling back to %s (multi-GPU capture may produce black frames)\n",
                    drm_capture_card_path(drm), render_node);
        }
    }

    /* Create FFmpeg VAAPI hardware device */
    AVBufferRef *va_hw_dev = NULL;
    if (av_hwdevice_ctx_create(&va_hw_dev, AV_HWDEVICE_TYPE_VAAPI, render_node, NULL, 0) < 0) {
        fprintf(stderr, "[main] failed to open VAAPI device %s\n", render_node);
        if (drm) drm_capture_close(drm);
        return 1;
    }

    GlVaapiPipeline *glp = gl_vaapi_create(va_hw_dev, render_node, out_w, out_h, cfg.res_mode, cfg.rotation,
                                           cfg.fallback_rotation, cfg.selftest_plane_rot);
    if (!glp) {
        av_buffer_unref(&va_hw_dev);
        if (drm) drm_capture_close(drm);
        return 1;
    }

    const bool replay_mode = (cfg.replay_sec > 0 && cfg.replay_dir && cfg.replay_dir[0]);
    const char *fmt_name = (!replay_mode && cfg.profile == PROF_MASTER_ULTRA) ? "matroska" : "mp4";
    const ProfileMode effective_audio_prof = replay_mode ? PROF_HIGH_QUALITY_MP4 : cfg.profile;

    const char *vcodec_name = "h264_vaapi";
    const AVCodec *vcodec = avcodec_find_encoder_by_name(vcodec_name);
    if (!vcodec) {
        fprintf(stderr, "[main] video encoder not found: %s\n", vcodec_name);
        gl_vaapi_destroy(glp);
        av_buffer_unref(&va_hw_dev);
        if (drm) drm_capture_close(drm);
        return 1;
    }

    AVCodecContext *venc = avcodec_alloc_context3(vcodec);
    if (!venc) {
        fprintf(stderr, "[main] failed to allocate video context\n");
        gl_vaapi_destroy(glp);
        av_buffer_unref(&va_hw_dev);
        if (drm) drm_capture_close(drm);
        return 1;
    }

    venc->width = out_w;
    venc->height = out_h;
    venc->time_base = (AVRational){1, cfg.fps};
    venc->framerate = (AVRational){cfg.fps, 1};
    venc->pix_fmt = AV_PIX_FMT_VAAPI;
    venc->gop_size = cfg.fps * 2;
    venc->max_b_frames = 0; /* low latency / ultra-low overhead on VCN */
    venc->profile = AV_PROFILE_H264_HIGH;
    venc->color_primaries = AVCOL_PRI_BT709;
    venc->color_trc = AVCOL_TRC_BT709;
    venc->colorspace = AVCOL_SPC_BT709;
    venc->color_range = AVCOL_RANGE_MPEG;
    venc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    av_opt_set(venc->priv_data, "rc_mode", "CQP", 0);
    int qp = 21;
    if (cfg.profile == PROF_HIGH_QUALITY_MP4) qp = 17;
    else if (cfg.profile == PROF_MASTER_ULTRA) qp = 13;
    av_opt_set_int(venc->priv_data, "qp", qp, 0);

    if (init_vaapi_frames_ctx(va_hw_dev, venc, out_w, out_h) < 0) {
        fprintf(stderr, "[main] failed to init VAAPI hw_frames_ctx\n");
        return 1;
    }
    if (avcodec_open2(venc, vcodec, NULL) < 0) {
        fprintf(stderr, "[main] avcodec_open2(%s) failed\n", vcodec_name);
        return 1;
    }

    /* Audio encoders setup */
    AVCodecContext *aenc = NULL;
    AVCodecContext *menc = NULL;
    bool want_audio = cfg.audio_system || cfg.audio_mic || cfg.selftest;
    bool dual_tracks = (cfg.separate_audio_tracks != 0 && cfg.audio_system && cfg.audio_mic);
    if (want_audio) {
        aenc = create_audio_encoder(effective_audio_prof, true);
        if (dual_tracks && aenc) {
            menc = create_audio_encoder(effective_audio_prof, true);
        }
    }

    MuxSink sink;
    memset(&sink, 0, sizeof(sink));
    pthread_mutex_init(&sink.mu, NULL);
    sink.venc = venc;
    sink.aenc = aenc;
    sink.menc = menc;
    sink.fmt_name = fmt_name;
    sink.fps = cfg.fps;
    sink.replay_sec = replay_mode ? cfg.replay_sec : 0;
    sink.replay_dir = replay_mode ? cfg.replay_dir : NULL;
    sink.max_keep_segs = replay_mode ? ((cfg.replay_sec / 2) + 2) : 0;
    if (sink.max_keep_segs > MAX_REPLAY_SEGS) sink.max_keep_segs = MAX_REPLAY_SEGS;

    char initial_path[1024];
    if (replay_mode) {
        sink.seg_counter = 1;
        snprintf(initial_path, sizeof(initial_path), "%s/seg_%06llu.mp4",
                 cfg.replay_dir, (unsigned long long)sink.seg_counter);
    } else {
        snprintf(initial_path, sizeof(initial_path), "%s", cfg.output_path);
    }

    pthread_mutex_lock(&sink.mu);
    int open_rc = mux_sink_open_file_locked(&sink, initial_path);
    pthread_mutex_unlock(&sink.mu);
    if (open_rc < 0) {
        fprintf(stderr, "[main] failed to open output container: %s\n", initial_path);
        return 1;
    }

    uint64_t t0_ns = deckrec_mono_ns();

    AudioCapture *ac = NULL;
    if (aenc) {
        ac = audio_capture_start(&sink, aenc, menc, (int64_t)t0_ns,
                                 cfg.audio_system, cfg.audio_mic,
                                 cfg.mic_gain, dual_tracks ? 1 : 0, cfg.selftest);
    }

    AVFrame *hw_frame = av_frame_alloc();
    uint64_t frame_idx = 0;
    int64_t last_pts = -1;
    uint64_t dropped = 0;
    uint64_t last_status_ns = t0_ns;
    int last_planes = 0;
    const uint64_t frame_step_ns = 1000000000ULL / (uint64_t)cfg.fps;
    write_status_json(cfg.status_file, 0, 0.0, 0, 0.0, out_w, out_h, vcodec_name,
                      0, 0, display_name, detected_rotation);

    while (!g_stop) {
        if (g_dump_replay && replay_mode) {
            pthread_mutex_lock(&sink.mu);
            if (sink.completed_count > 0) {
                mux_sink_dump_replay_manifest_locked(&sink);
                g_dump_replay = 0;
            }
            pthread_mutex_unlock(&sink.mu);
        }

        uint64_t now_ns = deckrec_mono_ns();
        double elapsed = (double)(now_ns - t0_ns) / 1e9;
        if (cfg.selftest && elapsed >= cfg.selftest_sec) break;

        CapturedFrame cf;
        memset(&cf, 0, sizeof(cf));
        if (!cfg.selftest) {
            if (drm_capture_grab(drm, cfg.include_overlays, cfg.include_cursor, &cf) != 0) {
                dropped++;
                struct timespec slp = { .tv_sec = 0, .tv_nsec = 4000000 };
                nanosleep(&slp, NULL);
                continue;
            }
            last_planes = cf.num_planes;
            if (cf.display_name[0]) {
                snprintf(display_name, sizeof(display_name), "%s", cf.display_name);
            }
            detected_rotation = deckrec_xform_to_deg(
                deckrec_resolve_xform(cf.panel_orientation, cfg.rotation, cfg.fallback_rotation));
        } else {
            last_planes = cfg.include_overlays ? 2 : 1;
        }

        if (av_hwframe_get_buffer(venc->hw_frames_ctx, hw_frame, 0) < 0) {
            if (!cfg.selftest) drm_capture_release_frame(&cf);
            break;
        }

        int rc = gl_vaapi_render_and_convert(glp, &cf, cfg.selftest, cfg.include_overlays,
                                             frame_idx, hw_frame);
        if (!cfg.selftest) drm_capture_release_frame(&cf);

        if (rc == 0) {
            int64_t pts = (int64_t)(((double)(deckrec_mono_ns() - t0_ns) / 1e9) * cfg.fps + 0.5);
            if (pts <= last_pts) pts = last_pts + 1;
            last_pts = pts;
            hw_frame->pts = pts;
            if (avcodec_send_frame(venc, hw_frame) >= 0) {
                drain_video_packets(venc, &sink);
            }
            frame_idx++;
        } else {
            dropped++;
        }
        av_frame_unref(hw_frame);

        uint64_t cur_ns = deckrec_mono_ns();
        if (cur_ns - last_status_ns >= 500000000ULL) {
            double el = (double)(cur_ns - t0_ns) / 1e9;
            int64_t bytes = mux_sink_current_bytes(&sink);
            write_status_json(cfg.status_file, frame_idx, el > 0 ? frame_idx / el : 0.0,
                              bytes, el, out_w, out_h, vcodec_name, last_planes, dropped,
                              display_name, detected_rotation);
            last_status_ns = cur_ns;
        }

        uint64_t next_ns = t0_ns + (uint64_t)(last_pts + 1) * frame_step_ns;
        cur_ns = deckrec_mono_ns();
        if (next_ns > cur_ns) {
            uint64_t diff = next_ns - cur_ns;
            struct timespec ts = {
                .tv_sec = (time_t)(diff / 1000000000ULL),
                .tv_nsec = (long)(diff % 1000000000ULL),
            };
            nanosleep(&ts, NULL);
        }
    }

    /* Flush audio first, then video */
    if (ac) audio_capture_stop_and_flush(ac);

    if (frame_idx > 0) {
        avcodec_send_frame(venc, NULL);
        drain_video_packets(venc, &sink);
    }

    pthread_mutex_lock(&sink.mu);
    mux_sink_close_current_locked(&sink, false);
    pthread_mutex_unlock(&sink.mu);
    pthread_mutex_destroy(&sink.mu);

    double total_el = (double)(deckrec_mono_ns() - t0_ns) / 1e9;
    write_status_json(cfg.status_file, frame_idx, total_el > 0 ? frame_idx / total_el : 0.0,
                      sink.total_written_bytes, total_el, out_w, out_h, vcodec_name, last_planes,
                      dropped, display_name, detected_rotation);

    av_frame_free(&hw_frame);
    if (menc) avcodec_free_context(&menc);
    if (aenc) avcodec_free_context(&aenc);
    avcodec_free_context(&venc);
    gl_vaapi_destroy(glp);
    av_buffer_unref(&va_hw_dev);
    if (drm) drm_capture_close(drm);
    return 0;
}
