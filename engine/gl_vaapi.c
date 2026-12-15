/* DeckRec Pro — Headless GBM + EGL/GLES2 Catmull-Rom compositor + VAAPI VPP RGB->NV12. */
#define _GNU_SOURCE
#include "deckrec.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#define RING_SLOTS 3

#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif

typedef struct {
    struct gbm_bo *bo;
    int dmabuf_fd;
    EGLImageKHR egl_img;
    GLuint gl_tex;
    GLuint fbo;
    VASurfaceID va_surface;
} RingSlot;

struct GlVaapiPipeline {
    int render_fd;
    struct gbm_device *gbm;
    EGLDisplay egl_dpy;
    EGLContext egl_ctx;

    PFNEGLGETPLATFORMDISPLAYEXTPROC eglGetPlatformDisplayEXT_fn;
    PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR_fn;
    PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR_fn;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES_fn;

    GLuint prog_bilinear;
    GLuint prog_bicubic;
    GLuint prog_2d; /* used by --selftest RGB overlay texture */

    GLuint selftest_bg_tex;
    GLuint selftest_bg_landscape_tex;
    GLuint selftest_ovl_tex;

    VADisplay va_dpy;
    VAConfigID vpp_cfg;
    VAContextID vpp_ctx;

    int out_w;
    int out_h;
    ResMode res_mode;
    RotationMode rot_override;
    int fallback_rotation;
    int selftest_plane_rot;

    RingSlot slots[RING_SLOTS];
    int slot_idx;
};

static const char *VERT_SRC =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  v_uv = a_uv;\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

static const char *FRAG_BILINEAR_EXT =
    "#extension GL_OES_EGL_image_external : require\n"
    "precision mediump float;\n"
    "uniform samplerExternalOES u_tex;\n"
    "uniform vec2 u_uv_min;\n"
    "uniform vec2 u_uv_max;\n"
    "uniform int u_opaque;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 uv = clamp(v_uv, u_uv_min, u_uv_max);\n"
    "  vec4 c = texture2D(u_tex, uv);\n"
    "  if (u_opaque == 1) c.a = 1.0;\n"
    "  gl_FragColor = c;\n"
    "}\n";

/* 16-tap Catmull-Rom bicubic interpolation for crisp 720p/800p -> 1080p upscaling */
static const char *FRAG_BICUBIC_EXT =
    "#extension GL_OES_EGL_image_external : require\n"
    "precision highp float;\n"
    "uniform samplerExternalOES u_tex;\n"
    "uniform vec2 u_tex_size;\n"
    "uniform vec2 u_uv_min;\n"
    "uniform vec2 u_uv_max;\n"
    "uniform int u_opaque;\n"
    "varying vec2 v_uv;\n"
    "vec4 sample_catmull(vec2 uv) {\n"
    "  vec2 pos = uv * u_tex_size - 0.5;\n"
    "  vec2 f = fract(pos);\n"
    "  vec2 base = floor(pos);\n"
    "  vec2 f2 = f * f;\n"
    "  vec2 f3 = f2 * f;\n"
    "  vec2 w0 = -0.5 * f + f2 - 0.5 * f3;\n"
    "  vec2 w1 = 1.0 - 2.5 * f2 + 1.5 * f3;\n"
    "  vec2 w2 = 0.5 * f + 2.0 * f2 - 1.5 * f3;\n"
    "  vec2 w3 = -0.5 * f2 + 0.5 * f3;\n"
    "  vec2 w12 = w1 + w2;\n"
    "  vec2 off12 = w2 / max(w12, vec2(1e-5));\n"
    "  vec2 tc0 = (base - 0.5) / u_tex_size;\n"
    "  vec2 tc12 = (base + 0.5 + off12) / u_tex_size;\n"
    "  vec2 tc3 = (base + 2.5) / u_tex_size;\n"
    "  tc0 = clamp(tc0, u_uv_min, u_uv_max);\n"
    "  tc12 = clamp(tc12, u_uv_min, u_uv_max);\n"
    "  tc3 = clamp(tc3, u_uv_min, u_uv_max);\n"
    "  vec4 row0 = texture2D(u_tex, vec2(tc0.x, tc0.y)) * w0.x +\n"
    "              texture2D(u_tex, vec2(tc12.x, tc0.y)) * w12.x +\n"
    "              texture2D(u_tex, vec2(tc3.x, tc0.y)) * w3.x;\n"
    "  vec4 row12 = texture2D(u_tex, vec2(tc0.x, tc12.y)) * w0.x +\n"
    "               texture2D(u_tex, vec2(tc12.x, tc12.y)) * w12.x +\n"
    "               texture2D(u_tex, vec2(tc3.x, tc12.y)) * w3.x;\n"
    "  vec4 row3 = texture2D(u_tex, vec2(tc0.x, tc3.y)) * w0.x +\n"
    "              texture2D(u_tex, vec2(tc12.x, tc3.y)) * w12.x +\n"
    "              texture2D(u_tex, vec2(tc3.x, tc3.y)) * w3.x;\n"
    "  return clamp(row0 * w0.y + row12 * w12.y + row3 * w3.y, 0.0, 1.0);\n"
    "}\n"
    "void main() {\n"
    "  vec4 c = sample_catmull(clamp(v_uv, u_uv_min, u_uv_max));\n"
    "  if (u_opaque == 1) c.a = 1.0;\n"
    "  gl_FragColor = c;\n"
    "}\n";

static const char *FRAG_2D =
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "uniform int u_opaque;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  vec4 c = texture2D(u_tex, clamp(v_uv, 0.0, 1.0));\n"
    "  if (u_opaque == 1) c.a = 1.0;\n"
    "  gl_FragColor = c;\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "[gl] shader compile error: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link_program(const char *vsrc, const char *fsrc) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vsrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fsrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "a_pos");
    glBindAttribLocation(p, 1, "a_uv");
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "[gl] program link error: %s\n", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

XformMode deckrec_resolve_xform(int drm_panel_orientation, RotationMode override_mode, int fallback_deg) {
    if (override_mode == ROT_0) return XFORM_NONE;
    if (override_mode == ROT_90) return XFORM_ROT_90_CW;
    if (override_mode == ROT_180) return XFORM_180;
    if (override_mode == ROT_270) return XFORM_ROT_270_CW;

    /* DRM_MODE_PANEL_ORIENTATION_*: 0=NORMAL, 1=BOTTOM_UP, 2=LEFT_UP, 3=RIGHT_UP */
    switch (drm_panel_orientation) {
    case 1: return XFORM_180;
    case 2: return XFORM_ROT_90_CW;
    case 3: return XFORM_ROT_270_CW;
    default:
        if (fallback_deg == 90) return XFORM_ROT_90_CW;
        if (fallback_deg == 180) return XFORM_180;
        if (fallback_deg == 270) return XFORM_ROT_270_CW;
        return XFORM_NONE;
    }
}

int deckrec_xform_to_deg(XformMode xf) {
    switch (xf) {
    case XFORM_ROT_90_CW: return 90;
    case XFORM_180: return 180;
    case XFORM_ROT_270_CW: return 270;
    case XFORM_NONE:
    default: return 0;
    }
}

void deckrec_compute_output_dims(uint32_t crtc_w, uint32_t crtc_h, XformMode xform,
                                 ResMode mode, int *out_w, int *out_h) {
    int log_w = (xform == XFORM_ROT_90_CW || xform == XFORM_ROT_270_CW) ? (int)crtc_h : (int)crtc_w;
    int log_h = (xform == XFORM_ROT_90_CW || xform == XFORM_ROT_270_CW) ? (int)crtc_w : (int)crtc_h;
    if (log_w <= 0) log_w = 1280;
    if (log_h <= 0) log_h = 800;

    switch (mode) {
    case RES_1080P_FIT:
    case RES_1080P_CROP:
    case RES_1080P_STRETCH:
        *out_w = 1920;
        *out_h = 1080;
        break;
    case RES_1200P:
        *out_w = 1920;
        *out_h = 1200;
        break;
    case RES_NATIVE:
    default:
        if (log_w > 4096 || log_h > 2304) {
            double sw = 4096.0 / (double)log_w;
            double sh = 2304.0 / (double)log_h;
            double sc = (sw < sh) ? sw : sh;
            log_w = (int)(log_w * sc);
            log_h = (int)(log_h * sc);
        }
        *out_w = (log_w & ~1);
        *out_h = (log_h & ~1);
        if (*out_w < 2) *out_w = 2;
        if (*out_h < 2) *out_h = 2;
        break;
    }
}

static void forward_xform(XformMode xform, float cx, float cy, float *lx, float *ly) {
    switch (xform) {
    case XFORM_ROT_90_CW:
        *lx = 1.0f - cy;
        *ly = cx;
        break;
    case XFORM_180:
        *lx = 1.0f - cx;
        *ly = 1.0f - cy;
        break;
    case XFORM_ROT_270_CW:
        *lx = cy;
        *ly = 1.0f - cx;
        break;
    case XFORM_NONE:
    default:
        *lx = cx;
        *ly = cy;
        break;
    }
}

static void logical_to_ndc(float lx, float ly, int log_w, int log_h,
                           int out_w, int out_h, ResMode mode,
                           float *ndc_x, float *ndc_y) {
    float src_ar = (float)log_w / (float)log_h;
    float dst_ar = (float)out_w / (float)out_h;
    float sx = 1.0f, sy = 1.0f;

    if (mode == RES_1080P_FIT || (mode == RES_1200P && fabsf(src_ar - dst_ar) > 0.02f)) {
        if (src_ar < dst_ar) sx = src_ar / dst_ar;
        else sy = dst_ar / src_ar;
    } else if (mode == RES_1080P_CROP) {
        if (src_ar < dst_ar) sy = dst_ar / src_ar;
        else sx = src_ar / dst_ar;
    }

    float ox = 0.5f + (lx - 0.5f) * sx;
    float oy = 0.5f + (ly - 0.5f) * sy;
    *ndc_x = ox * 2.0f - 1.0f;
    *ndc_y = oy * 2.0f - 1.0f;
}

static void apply_plane_rotation_uv(uint64_t plane_rot, float tx, float ty,
                                    float *sx, float *sy) {
    uint64_t rot = plane_rot & DRM_MODE_ROTATE_MASK;
    float rx = tx, ry = ty;
    if (rot & DRM_MODE_ROTATE_90) {
        rx = 1.0f - ty;
        ry = tx;
    } else if (rot & DRM_MODE_ROTATE_180) {
        rx = 1.0f - tx;
        ry = 1.0f - ty;
    } else if (rot & DRM_MODE_ROTATE_270) {
        rx = ty;
        ry = 1.0f - tx;
    }
    if (plane_rot & DRM_MODE_REFLECT_X) {
        rx = 1.0f - rx;
    }
    if (plane_rot & DRM_MODE_REFLECT_Y) {
        ry = 1.0f - ry;
    }
    *sx = rx;
    *sy = ry;
}

static void compute_plane_quad(float crtc_x, float crtc_y, float crtc_w, float crtc_h,
                               float src_x, float src_y, float src_w, float src_h,
                               uint64_t plane_rot,
                               int raw_crtc_w, int raw_crtc_h,
                               XformMode xform, int out_w, int out_h, ResMode mode,
                               GLfloat pos[8], GLfloat uv[8]) {
    int log_w = (xform == XFORM_ROT_90_CW || xform == XFORM_ROT_270_CW) ? raw_crtc_h : raw_crtc_w;
    int log_h = (xform == XFORM_ROT_90_CW || xform == XFORM_ROT_270_CW) ? raw_crtc_w : raw_crtc_h;

    const float tx[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
    const float ty[4] = { 0.0f, 0.0f, 1.0f, 1.0f };

    for (int i = 0; i < 4; i++) {
        float cx = crtc_x + tx[i] * crtc_w;
        float cy = crtc_y + ty[i] * crtc_h;
        float lx, ly;
        forward_xform(xform, cx, cy, &lx, &ly);
        logical_to_ndc(lx, ly, log_w, log_h, out_w, out_h, mode, &pos[i * 2 + 0], &pos[i * 2 + 1]);

        float sx, sy;
        apply_plane_rotation_uv(plane_rot, tx[i], ty[i], &sx, &sy);
        uv[i * 2 + 0] = src_x + sx * src_w;
        uv[i * 2 + 1] = src_y + sy * src_h;
    }
}

static int init_ring_slot(GlVaapiPipeline *p, RingSlot *slot) {
    uint64_t linear = DRM_FORMAT_MOD_LINEAR;
    slot->bo = gbm_bo_create_with_modifiers(p->gbm, (uint32_t)p->out_w, (uint32_t)p->out_h,
                                            GBM_FORMAT_ARGB8888, &linear, 1);
    if (!slot->bo) {
        slot->bo = gbm_bo_create(p->gbm, (uint32_t)p->out_w, (uint32_t)p->out_h,
                                 GBM_FORMAT_ARGB8888, GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
    }
    if (!slot->bo) {
        fprintf(stderr, "[gbm] gbm_bo_create failed\n");
        return -1;
    }

    slot->dmabuf_fd = gbm_bo_get_fd(slot->bo);
    if (slot->dmabuf_fd < 0) {
        fprintf(stderr, "[gbm] gbm_bo_get_fd failed\n");
        return -1;
    }
    uint32_t stride = gbm_bo_get_stride(slot->bo);
    uint32_t offset = gbm_bo_get_offset(slot->bo, 0);
    uint64_t modifier = gbm_bo_get_modifier(slot->bo);

    /* Import into EGL texture -> FBO */
    EGLint egl_attrs[24];
    int n = 0;
    egl_attrs[n++] = EGL_WIDTH; egl_attrs[n++] = p->out_w;
    egl_attrs[n++] = EGL_HEIGHT; egl_attrs[n++] = p->out_h;
    egl_attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT; egl_attrs[n++] = (EGLint)DRM_FORMAT_ARGB8888;
    egl_attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT; egl_attrs[n++] = slot->dmabuf_fd;
    egl_attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; egl_attrs[n++] = (EGLint)offset;
    egl_attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT; egl_attrs[n++] = (EGLint)stride;
    if (modifier != DRM_FORMAT_MOD_INVALID) {
        egl_attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
        egl_attrs[n++] = (EGLint)(modifier & 0xffffffffULL);
        egl_attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
        egl_attrs[n++] = (EGLint)(modifier >> 32);
    }
    egl_attrs[n++] = EGL_NONE;

    slot->egl_img = p->eglCreateImageKHR_fn(p->egl_dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, egl_attrs);
    if (slot->egl_img == EGL_NO_IMAGE_KHR) {
        fprintf(stderr, "[egl] eglCreateImageKHR failed for output ring slot (0x%x)\n", eglGetError());
        return -1;
    }

    glGenTextures(1, &slot->gl_tex);
    glBindTexture(GL_TEXTURE_2D, slot->gl_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p->glEGLImageTargetTexture2DOES_fn(GL_TEXTURE_2D, slot->egl_img);
    glBindTexture(GL_TEXTURE_2D, 0);

    glGenFramebuffers(1, &slot->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, slot->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, slot->gl_tex, 0);
    GLenum fb_st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (fb_st != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[gl] FBO incomplete: 0x%x\n", fb_st);
        return -1;
    }

    /* Import the exact same DMA-BUF FD into VAAPI RGB VASurfaceID */
    VADRMPRIMESurfaceDescriptor prime;
    memset(&prime, 0, sizeof(prime));
    prime.fourcc = VA_FOURCC_BGRA;
    prime.width = (uint32_t)p->out_w;
    prime.height = (uint32_t)p->out_h;
    prime.num_objects = 1;
    prime.objects[0].fd = slot->dmabuf_fd;
    prime.objects[0].size = stride * (uint32_t)p->out_h;
    prime.objects[0].drm_format_modifier = (modifier == DRM_FORMAT_MOD_INVALID) ? DRM_FORMAT_MOD_LINEAR : modifier;
    prime.num_layers = 1;
    prime.layers[0].drm_format = DRM_FORMAT_ARGB8888;
    prime.layers[0].num_planes = 1;
    prime.layers[0].object_index[0] = 0;
    prime.layers[0].offset[0] = offset;
    prime.layers[0].pitch[0] = stride;

    VASurfaceAttrib va_attrs[2];
    va_attrs[0].type = VASurfaceAttribMemoryType;
    va_attrs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    va_attrs[0].value.type = VAGenericValueTypeInteger;
    va_attrs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;

    va_attrs[1].type = VASurfaceAttribExternalBufferDescriptor;
    va_attrs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    va_attrs[1].value.type = VAGenericValueTypePointer;
    va_attrs[1].value.value.p = &prime;

    VAStatus st = vaCreateSurfaces(p->va_dpy, VA_RT_FORMAT_RGB32, (unsigned)p->out_w, (unsigned)p->out_h,
                                   &slot->va_surface, 1, va_attrs, 2);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaCreateSurfaces PRIME2 failed: %s\n", vaErrorStr(st));
        return -1;
    }
    return 0;
}

static void create_selftest_textures(GlVaapiPipeline *p) {
    /* Primary simulated 800x1280 Steam Deck LCD portrait buffer (RIGHT_UP: Right edge = Top of 1280x800!).
       Paint colored quadrants so orientation & R/G/B channel order are unambiguously testable:
       - Landscape Top-Left    (portrait x>400, y<640)  = RED    (255, 20, 20)
       - Landscape Top-Right   (portrait x>400, y>=640) = GREEN  (20, 255, 20)
       - Landscape Bottom-Left (portrait x<=400, y<640) = BLUE   (20, 20, 255)
       - Landscape Bottom-Right(portrait x<=400, y>=640)= YELLOW (255, 235, 20)
       Note: GL_RGBA memory byte order is [R, G, B, A]. */
    const int pw = 800, ph = 1280;
    uint8_t *bg = malloc((size_t)pw * ph * 4);
    if (bg) {
        for (int y = 0; y < ph; y++) {
            for (int x = 0; x < pw; x++) {
                uint8_t r = 0, g = 0, b = 0;
                if (x >= pw / 2 && y < ph / 2) { r = 240; g = 20; b = 20; }       /* Landscape TL: Red */
                else if (x >= pw / 2 && y >= ph / 2) { r = 20; g = 240; b = 20; } /* Landscape TR: Green */
                else if (x < pw / 2 && y < ph / 2) { r = 20; g = 20; b = 240; }   /* Landscape BL: Blue */
                else { r = 240; g = 220; b = 20; }                                /* Landscape BR: Yellow */
                size_t idx = ((size_t)y * pw + x) * 4;
                bg[idx + 0] = r; bg[idx + 1] = g; bg[idx + 2] = b; bg[idx + 3] = 255;
            }
        }
        glGenTextures(1, &p->selftest_bg_tex);
        glBindTexture(GL_TEXTURE_2D, p->selftest_bg_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pw, ph, 0, GL_RGBA, GL_UNSIGNED_BYTE, bg);
        free(bg);
    }

    /* Upright landscape 1280x800 quadrant texture (used to verify DRM_MODE_ROTATE_270 plane rotation) */
    const int lw = 1280, lh = 800;
    uint8_t *lbg = malloc((size_t)lw * lh * 4);
    if (lbg) {
        for (int y = 0; y < lh; y++) {
            for (int x = 0; x < lw; x++) {
                uint8_t r = 0, g = 0, b = 0;
                if (x < lw / 2 && y < lh / 2) { r = 240; g = 20; b = 20; }       /* TL: Red */
                else if (x >= lw / 2 && y < lh / 2) { r = 20; g = 240; b = 20; } /* TR: Green */
                else if (x < lw / 2 && y >= lh / 2) { r = 20; g = 20; b = 240; } /* BL: Blue */
                else { r = 240; g = 220; b = 20; }                               /* BR: Yellow */
                size_t idx = ((size_t)y * lw + x) * 4;
                lbg[idx + 0] = r; lbg[idx + 1] = g; lbg[idx + 2] = b; lbg[idx + 3] = 255;
            }
        }
        glGenTextures(1, &p->selftest_bg_landscape_tex);
        glBindTexture(GL_TEXTURE_2D, p->selftest_bg_landscape_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, lw, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, lbg);
        free(lbg);
    }

    /* Simulated alpha-blended Steam Performance Overlay bar (white text-like block inside dark translucent pill) */
    const int ow = 64, oh = 256;
    uint8_t *ov = calloc((size_t)ow * oh, 4);
    if (ov) {
        for (int y = 0; y < oh; y++) {
            for (int x = 0; x < ow; x++) {
                size_t idx = ((size_t)y * ow + x) * 4;
                if (x > 16 && x < 48 && y > 32 && y < 224) {
                    /* Bright cyan-white bar, premultiplied alpha 0.85 */
                    ov[idx + 0] = 216; ov[idx + 1] = 216; ov[idx + 2] = 216; ov[idx + 3] = 216;
                } else {
                    /* Translucent dark pill background, premultiplied alpha 0.55 */
                    ov[idx + 0] = 0; ov[idx + 1] = 0; ov[idx + 2] = 0; ov[idx + 3] = 140;
                }
            }
        }
        glGenTextures(1, &p->selftest_ovl_tex);
        glBindTexture(GL_TEXTURE_2D, p->selftest_ovl_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ow, oh, 0, GL_RGBA, GL_UNSIGNED_BYTE, ov);
        free(ov);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}

GlVaapiPipeline *gl_vaapi_create(AVBufferRef *va_hw_dev, const char *render_node,
                                 int out_w, int out_h,
                                 ResMode res_mode, RotationMode rot_override,
                                 int fallback_rotation, int selftest_plane_rot) {
    GlVaapiPipeline *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->render_fd = -1;
    p->vpp_cfg = VA_INVALID_ID;
    p->vpp_ctx = VA_INVALID_ID;
    p->out_w = out_w;
    p->out_h = out_h;
    p->res_mode = res_mode;
    p->rot_override = rot_override;
    p->fallback_rotation = fallback_rotation;
    p->selftest_plane_rot = selftest_plane_rot;
    for (int i = 0; i < RING_SLOTS; i++) {
        p->slots[i].dmabuf_fd = -1;
        p->slots[i].egl_img = EGL_NO_IMAGE_KHR;
        p->slots[i].va_surface = VA_INVALID_SURFACE;
    }

    AVHWDeviceContext *hwdev = (AVHWDeviceContext *)va_hw_dev->data;
    AVVAAPIDeviceContext *vactx = (AVVAAPIDeviceContext *)hwdev->hwctx;
    p->va_dpy = vactx->display;

    /* GBM/EGL device must live on the same GPU as the scanout card, so the
     * caller resolves the render node from the captured DRM card (multi-GPU). */
    const char *rnode = (render_node && render_node[0]) ? render_node : "/dev/dri/renderD128";
    p->render_fd = open(rnode, O_RDWR | O_CLOEXEC);
    if (p->render_fd < 0) {
        fprintf(stderr, "[gl] cannot open %s: %s\n", rnode, strerror(errno));
        goto fail;
    }
    p->gbm = gbm_create_device(p->render_fd);
    if (!p->gbm) {
        fprintf(stderr, "[gl] gbm_create_device failed\n");
        goto fail;
    }

    p->eglGetPlatformDisplayEXT_fn =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    p->eglCreateImageKHR_fn =
        (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    p->eglDestroyImageKHR_fn =
        (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    p->glEGLImageTargetTexture2DOES_fn =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");

    if (!p->eglCreateImageKHR_fn || !p->eglDestroyImageKHR_fn || !p->glEGLImageTargetTexture2DOES_fn) {
        fprintf(stderr, "[egl] required EGLImage/DMA-BUF extensions unavailable\n");
        goto fail;
    }

    if (p->eglGetPlatformDisplayEXT_fn) {
        p->egl_dpy = p->eglGetPlatformDisplayEXT_fn(EGL_PLATFORM_GBM_KHR, p->gbm, NULL);
    }
    if (p->egl_dpy == EGL_NO_DISPLAY) {
        p->egl_dpy = eglGetDisplay((EGLNativeDisplayType)p->gbm);
    }
    if (p->egl_dpy == EGL_NO_DISPLAY || !eglInitialize(p->egl_dpy, NULL, NULL)) {
        fprintf(stderr, "[egl] eglInitialize failed\n");
        goto fail;
    }
    eglBindAPI(EGL_OPENGL_ES_API);

    const EGLint cfg_attrs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE,
    };
    EGLConfig cfg = NULL;
    EGLint n_cfg = 0;
    eglChooseConfig(p->egl_dpy, cfg_attrs, &cfg, 1, &n_cfg);
    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    p->egl_ctx = eglCreateContext(p->egl_dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (p->egl_ctx == EGL_NO_CONTEXT) {
        fprintf(stderr, "[egl] eglCreateContext failed (0x%x)\n", eglGetError());
        goto fail;
    }
    if (!eglMakeCurrent(p->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, p->egl_ctx)) {
        fprintf(stderr, "[egl] eglMakeCurrent surfaceless failed (0x%x)\n", eglGetError());
        goto fail;
    }

    p->prog_bilinear = link_program(VERT_SRC, FRAG_BILINEAR_EXT);
    p->prog_bicubic = link_program(VERT_SRC, FRAG_BICUBIC_EXT);
    p->prog_2d = link_program(VERT_SRC, FRAG_2D);
    if (!p->prog_bilinear || !p->prog_bicubic || !p->prog_2d) {
        goto fail;
    }

    VAStatus st = vaCreateConfig(p->va_dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &p->vpp_cfg);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] VPP vaCreateConfig failed: %s\n", vaErrorStr(st));
        goto fail;
    }
    st = vaCreateContext(p->va_dpy, p->vpp_cfg, out_w, out_h, VA_PROGRESSIVE, NULL, 0, &p->vpp_ctx);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] VPP vaCreateContext failed: %s\n", vaErrorStr(st));
        goto fail;
    }

    for (int i = 0; i < RING_SLOTS; i++) {
        if (init_ring_slot(p, &p->slots[i]) != 0) goto fail;
    }

    return p;

fail:
    gl_vaapi_destroy(p);
    return NULL;
}

void gl_vaapi_destroy(GlVaapiPipeline *p) {
    if (!p) return;
    if (p->egl_dpy != EGL_NO_DISPLAY && p->egl_ctx != EGL_NO_CONTEXT) {
        eglMakeCurrent(p->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, p->egl_ctx);
        if (p->selftest_bg_tex) glDeleteTextures(1, &p->selftest_bg_tex);
        if (p->selftest_bg_landscape_tex) glDeleteTextures(1, &p->selftest_bg_landscape_tex);
        if (p->selftest_ovl_tex) glDeleteTextures(1, &p->selftest_ovl_tex);
        if (p->prog_bilinear) glDeleteProgram(p->prog_bilinear);
        if (p->prog_bicubic) glDeleteProgram(p->prog_bicubic);
        if (p->prog_2d) glDeleteProgram(p->prog_2d);
    }
    for (int i = 0; i < RING_SLOTS; i++) {
        RingSlot *s = &p->slots[i];
        if (s->fbo) glDeleteFramebuffers(1, &s->fbo);
        if (s->gl_tex) glDeleteTextures(1, &s->gl_tex);
        if (s->egl_img != EGL_NO_IMAGE_KHR && p->eglDestroyImageKHR_fn) {
            p->eglDestroyImageKHR_fn(p->egl_dpy, s->egl_img);
        }
        if (s->va_surface != VA_INVALID_SURFACE && p->va_dpy) {
            vaDestroySurfaces(p->va_dpy, &s->va_surface, 1);
        }
        if (s->dmabuf_fd >= 0) close(s->dmabuf_fd);
        if (s->bo) gbm_bo_destroy(s->bo);
    }
    if (p->vpp_ctx != VA_INVALID_ID && p->va_dpy) vaDestroyContext(p->va_dpy, p->vpp_ctx);
    if (p->vpp_cfg != VA_INVALID_ID && p->va_dpy) vaDestroyConfig(p->va_dpy, p->vpp_cfg);
    if (p->egl_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(p->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (p->egl_ctx != EGL_NO_CONTEXT) eglDestroyContext(p->egl_dpy, p->egl_ctx);
        eglTerminate(p->egl_dpy);
    }
    if (p->gbm) gbm_device_destroy(p->gbm);
    if (p->render_fd >= 0) close(p->render_fd);
    free(p);
}

static EGLImageKHR import_dmabuf_plane(GlVaapiPipeline *p, const CapturedPlane *cp) {
    EGLint attrs[48];
    int n = 0;
    attrs[n++] = EGL_WIDTH; attrs[n++] = (EGLint)cp->fb_w;
    attrs[n++] = EGL_HEIGHT; attrs[n++] = (EGLint)cp->fb_h;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT; attrs[n++] = (EGLint)cp->fourcc;

    static const EGLint fd_keys[4] = {
        EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
        EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT,
    };
    static const EGLint off_keys[4] = {
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
        EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT,
    };
    static const EGLint pitch_keys[4] = {
        EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
        EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
    };
    static const EGLint mod_lo_keys[4] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
    };
    static const EGLint mod_hi_keys[4] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT,
    };

    for (int k = 0; k < cp->num_planes && k < 4; k++) {
        attrs[n++] = fd_keys[k]; attrs[n++] = cp->fds[k];
        attrs[n++] = off_keys[k]; attrs[n++] = (EGLint)cp->offsets[k];
        attrs[n++] = pitch_keys[k]; attrs[n++] = (EGLint)cp->pitches[k];
        if (cp->modifiers[k] != DRM_FORMAT_MOD_INVALID) {
            attrs[n++] = mod_lo_keys[k]; attrs[n++] = (EGLint)(cp->modifiers[k] & 0xffffffffULL);
            attrs[n++] = mod_hi_keys[k]; attrs[n++] = (EGLint)(cp->modifiers[k] >> 32);
        }
    }
    attrs[n++] = EGL_NONE;
    return p->eglCreateImageKHR_fn(p->egl_dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
}

static void draw_quad(const GLfloat pos[8], const GLfloat uv[8]) {
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, uv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
}

int gl_vaapi_render_and_convert(GlVaapiPipeline *p,
                                const CapturedFrame *frame,
                                int selftest,
                                int include_overlays,
                                uint64_t frame_idx,
                                AVFrame *dst_nv12_vaapi) {
    if (!p || !dst_nv12_vaapi) return -1;
    eglMakeCurrent(p->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, p->egl_ctx);

    RingSlot *slot = &p->slots[p->slot_idx];
    p->slot_idx = (p->slot_idx + 1) % RING_SLOTS;

    glBindFramebuffer(GL_FRAMEBUFFER, slot->fbo);
    glViewport(0, 0, p->out_w, p->out_h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (selftest) {
        if (!p->selftest_bg_tex) create_selftest_textures(p);
        XformMode xf = deckrec_resolve_xform(3, p->rot_override, p->fallback_rotation); /* Steam Deck RIGHT_UP */

        GLfloat pos[8], uv[8];
        glDisable(GL_BLEND);
        glUseProgram(p->prog_2d);
        glActiveTexture(GL_TEXTURE0);
        uint64_t bg_plane_rot = DRM_MODE_ROTATE_0;
        if (p->selftest_plane_rot == 270 && p->selftest_bg_landscape_tex) {
            glBindTexture(GL_TEXTURE_2D, p->selftest_bg_landscape_tex);
            bg_plane_rot = DRM_MODE_ROTATE_270;
        } else {
            glBindTexture(GL_TEXTURE_2D, p->selftest_bg_tex);
        }
        glUniform1i(glGetUniformLocation(p->prog_2d, "u_tex"), 0);
        glUniform1i(glGetUniformLocation(p->prog_2d, "u_opaque"), 1);
        compute_plane_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f,
                           bg_plane_rot,
                           800, 1280, xf, p->out_w, p->out_h, p->res_mode, pos, uv);
        draw_quad(pos, uv);

        if (include_overlays && p->selftest_ovl_tex) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glBindTexture(GL_TEXTURE_2D, p->selftest_ovl_tex);
            glUniform1i(glGetUniformLocation(p->prog_2d, "u_opaque"), 0);
            /* Top-right overlay bar in Steam Deck portrait space: right edge (x=720..784), y=40..360 (slightly animated) */
            float dy = (float)((frame_idx % 30) * 2) / 1280.0f;
            compute_plane_quad(710.0f / 800.0f, 40.0f / 1280.0f + dy, 72.0f / 800.0f, 260.0f / 1280.0f,
                               0.0f, 0.0f, 1.0f, 1.0f,
                               DRM_MODE_ROTATE_0,
                               800, 1280, xf, p->out_w, p->out_h, p->res_mode, pos, uv);
            draw_quad(pos, uv);
            glDisable(GL_BLEND);
        }
        glBindTexture(GL_TEXTURE_2D, 0);
    } else if (frame && frame->num_planes > 0) {
        XformMode xf = deckrec_resolve_xform(frame->panel_orientation, p->rot_override, p->fallback_rotation);
        int log_w = (xf == XFORM_ROT_90_CW || xf == XFORM_ROT_270_CW) ? (int)frame->crtc_h : (int)frame->crtc_w;
        int log_h = (xf == XFORM_ROT_90_CW || xf == XFORM_ROT_270_CW) ? (int)frame->crtc_w : (int)frame->crtc_h;
        EGLImageKHR imgs[DECKREC_MAX_PLANES];
        GLuint texs[DECKREC_MAX_PLANES];
        int n_imgs = 0;
        memset(imgs, 0, sizeof(imgs));
        memset(texs, 0, sizeof(texs));

        glActiveTexture(GL_TEXTURE0);
        for (int i = 0; i < frame->num_planes; i++) {
            const CapturedPlane *cp = &frame->planes[i];
            EGLImageKHR img = import_dmabuf_plane(p, cp);
            if (img == EGL_NO_IMAGE_KHR) continue;

            GLuint tex = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            p->glEGLImageTargetTexture2DOES_fn(GL_TEXTURE_EXTERNAL_OES, img);

            imgs[n_imgs] = img;
            texs[n_imgs] = tex;
            n_imgs++;

            bool upscaling = (log_w < p->out_w && log_h < p->out_h) &&
                             (p->res_mode != RES_NATIVE);
            GLuint prog = (upscaling && cp->plane_type == 1) ? p->prog_bicubic : p->prog_bilinear;
            glUseProgram(prog);
            glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
            glUniform1i(glGetUniformLocation(prog, "u_opaque"), cp->is_opaque ? 1 : 0);

            float half_px = 0.5f / (float)(cp->fb_w > 0 ? cp->fb_w : 1);
            float half_py = 0.5f / (float)(cp->fb_h > 0 ? cp->fb_h : 1);
            glUniform2f(glGetUniformLocation(prog, "u_uv_min"),
                        cp->src_x + half_px, cp->src_y + half_py);
            glUniform2f(glGetUniformLocation(prog, "u_uv_max"),
                        cp->src_x + cp->src_w - half_px, cp->src_y + cp->src_h - half_py);
            if (prog == p->prog_bicubic) {
                glUniform2f(glGetUniformLocation(prog, "u_tex_size"),
                            (float)cp->fb_w, (float)cp->fb_h);
            }

            if (cp->is_opaque) {
                glDisable(GL_BLEND);
            } else {
                glEnable(GL_BLEND);
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            }

            GLfloat pos[8], uv[8];
            compute_plane_quad(cp->crtc_x, cp->crtc_y, cp->crtc_w, cp->crtc_h,
                               cp->src_x, cp->src_y, cp->src_w, cp->src_h,
                               cp->plane_rotation,
                               (int)frame->crtc_w, (int)frame->crtc_h,
                               xf, p->out_w, p->out_h, p->res_mode, pos, uv);
            draw_quad(pos, uv);
        }
        glDisable(GL_BLEND);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
        glFinish();

        for (int i = 0; i < n_imgs; i++) {
            if (texs[i]) glDeleteTextures(1, &texs[i]);
            if (imgs[i] != EGL_NO_IMAGE_KHR) p->eglDestroyImageKHR_fn(p->egl_dpy, imgs[i]);
        }
    }

    if (selftest) glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    /* VAAPI VPP zero-copy RGB -> NV12 (BT.709 limited range) directly into encoder's VAAPI frame */
    VASurfaceID dst_surface = (VASurfaceID)(uintptr_t)dst_nv12_vaapi->data[3];
    VAProcPipelineParameterBuffer vpp_param;
    memset(&vpp_param, 0, sizeof(vpp_param));
    vpp_param.surface = slot->va_surface;
    vpp_param.surface_color_standard = VAProcColorStandardBT709;
    vpp_param.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
    vpp_param.output_color_standard = VAProcColorStandardBT709;
    vpp_param.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
    vpp_param.output_background_color = 0xFF000000U;

    VABufferID param_buf = VA_INVALID_ID;
    VAStatus st = vaCreateBuffer(p->va_dpy, p->vpp_ctx, VAProcPipelineParameterBufferType,
                                 sizeof(vpp_param), 1, &vpp_param, &param_buf);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] VPP vaCreateBuffer failed: %s\n", vaErrorStr(st));
        return -1;
    }
    st = vaBeginPicture(p->va_dpy, p->vpp_ctx, dst_surface);
    if (st == VA_STATUS_SUCCESS) {
        st = vaRenderPicture(p->va_dpy, p->vpp_ctx, &param_buf, 1);
    }
    if (st == VA_STATUS_SUCCESS) {
        st = vaEndPicture(p->va_dpy, p->vpp_ctx);
    }
    vaDestroyBuffer(p->va_dpy, param_buf);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] VPP render failed: %s\n", vaErrorStr(st));
        return -1;
    }
    return 0;
}
