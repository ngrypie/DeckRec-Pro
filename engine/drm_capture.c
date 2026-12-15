/* DeckRec Pro — Zero-copy DRM/KMS universal plane capture. */
#define _GNU_SOURCE
#include "deckrec.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#ifndef DRM_RDWR
#define DRM_RDWR O_RDWR
#endif

struct DrmCapture {
    int fd;
    char card_path[32]; /* e.g. "/dev/dri/card0" — the card we scan out from */
};

/* Extract the PCI bus ID (e.g. "0000:05:00.0") from a sysfs device path.
 * The resolved path looks like
 *   /sys/devices/pci0000:00/.../0000:05:00.0/drm/card0
 * so we scan every component, not just the last one. */
static bool sysfs_pci_bus_id(const char *link_path, char *out, size_t out_sz) {
    char real[PATH_MAX];
    if (!realpath(link_path, real)) return false;
    /* Walk components back-to-front; the PCI BDF is the deepest one. */
    char *end = real + strlen(real);
    while (end > real) {
        char *start = end;
        while (start > real && *(start - 1) != '/') start--;
        size_t len = (size_t)(end - start);
        /* PCI BDF: dddd:bb:ss.f */
        if (len == 12 && start[4] == ':' && start[7] == ':' && start[10] == '.') {
            bool ok = true;
            for (int i = 0; i < 12; i++) {
                if (i == 4 || i == 7 || i == 10) continue;
                char c = start[i];
                bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
                if (!hex) { ok = false; break; }
            }
            if (ok) {
                if (len + 1 > out_sz) return false;
                memcpy(out, start, len);
                out[len] = '\0';
                return true;
            }
        }
        end = start;
        while (end > real && *(end - 1) == '/') end--;
    }
    return false;
}

/*
 * Resolve the /dev/dri/renderD* node belonging to the DRM card we capture
 * from. On multi-GPU systems (iGPU + eGPU) the scanout card and the default
 * render node (renderD128, usually the iGPU) can be different devices.
 * VAAPI/GBM/EGL work MUST happen on the same GPU that owns the scanout
 * framebuffers, otherwise imported dma-bufs decode to black.
 */
const char *drm_capture_card_path(DrmCapture *cap) {
    return cap ? cap->card_path : NULL;
}

int drm_capture_render_node(DrmCapture *cap, char *buf, size_t buf_sz) {
    if (!cap || !buf || buf_sz == 0) return -1;
    /* "/dev/dri/card0" -> "/sys/class/drm/card0" */
    const char *base = strrchr(cap->card_path, '/');
    if (!base) return -1;
    char card_sys[64], conn_sys[80];
    snprintf(card_sys, sizeof(card_sys), "/sys/class/drm%s", base);
    snprintf(conn_sys, sizeof(conn_sys), "%s/device", card_sys);
    char pci[32];
    if (!sysfs_pci_bus_id(conn_sys, pci, sizeof(pci))) return -1;

    /* Render node minors start at 128 (renderD128 = first GPU, ...), so
     * scan the whole minor space rather than just 0..15. */
    for (int idx = 0; idx < 256; idx++) {
        char rend_sys[80];
        snprintf(rend_sys, sizeof(rend_sys), "/sys/class/drm/renderD%d", idx);
        char probe[96];
        snprintf(probe, sizeof(probe), "%s/device", rend_sys);
        char rpci[32];
        if (!sysfs_pci_bus_id(probe, rpci, sizeof(rpci))) continue;
        if (strcmp(rpci, pci) == 0) {
            snprintf(buf, buf_sz, "/dev/dri/renderD%d", idx);
            return 0;
        }
    }
    return -1;
}

static const char *connector_type_name(uint32_t ctype) {
    switch (ctype) {
    case 1: return "VGA";
    case 2: return "DVI-I";
    case 3: return "DVI-D";
    case 4: return "DVI-A";
    case 5: return "Composite";
    case 6: return "SVIDEO";
    case 7: return "LVDS";
    case 8: return "Component";
    case 9: return "9PinDIN";
    case 10: return "DP";
    case 11: return "HDMI-A";
    case 12: return "HDMI-B";
    case 13: return "TV";
    case 14: return "eDP";
    case 15: return "Virtual";
    case 16: return "DSI";
    case 17: return "DPI";
    case DRM_MODE_CONNECTOR_WRITEBACK: return "Writeback";
    case 19: return "SPI";
    case 20: return "USB";
    default: return "Display";
    }
}

static bool is_internal_connector(uint32_t ctype) {
    return ctype == 14 /* eDP */ || ctype == 7 /* LVDS */ ||
           ctype == 16 /* DSI */ || ctype == 17 /* DPI */;
}

static int count_active_planes_for_crtc(int fd, const drmModePlaneRes *pres, uint32_t crtc_id) {
    if (!pres || crtc_id == 0) return 0;
    int count = 0;
    for (uint32_t i = 0; i < pres->count_planes; i++) {
        drmModePlane *plane = drmModeGetPlane(fd, pres->planes[i]);
        if (!plane) continue;
        if (plane->crtc_id == crtc_id && plane->fb_id != 0) {
            count++;
        }
        drmModeFreePlane(plane);
    }
    return count;
}

static bool is_crtc_active(int fd, uint32_t crtc_id) {
    bool active = true;
    drmModeObjectProperties *props =
        drmModeObjectGetProperties(fd, crtc_id, DRM_MODE_OBJECT_CRTC);
    if (!props) return true;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *pr = drmModeGetProperty(fd, props->props[i]);
        if (!pr) continue;
        if (strcmp(pr->name, "ACTIVE") == 0) {
            active = (props->prop_values[i] != 0);
            drmModeFreeProperty(pr);
            break;
        }
        drmModeFreeProperty(pr);
    }
    drmModeFreeObjectProperties(props);
    return active;
}

static uint32_t resolve_connector_crtc_id(int fd, const drmModeConnector *conn) {
    uint32_t crtc_id = 0;
    if (conn->encoder_id != 0) {
        drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoder_id);
        if (enc) {
            crtc_id = enc->crtc_id;
            drmModeFreeEncoder(enc);
        }
    }
    if (crtc_id == 0) {
        for (int p = 0; p < conn->count_props; p++) {
            drmModePropertyRes *prop = drmModeGetProperty(fd, conn->props[p]);
            if (!prop) continue;
            if (strcmp(prop->name, "CRTC_ID") == 0 && conn->prop_values[p] != 0) {
                crtc_id = (uint32_t)conn->prop_values[p];
                drmModeFreeProperty(prop);
                break;
            }
            drmModeFreeProperty(prop);
        }
    }
    return crtc_id;
}

static int read_panel_orientation(int fd, const drmModeConnector *conn) {
    int orientation = 0;
    for (int p = 0; p < conn->count_props; p++) {
        drmModePropertyRes *prop = drmModeGetProperty(fd, conn->props[p]);
        if (!prop) continue;
        if (strcmp(prop->name, "panel orientation") == 0) {
            uint64_t val = conn->prop_values[p];
            bool matched_enum = false;
            if (prop->enums && prop->count_enums > 0) {
                for (int e = 0; e < prop->count_enums; e++) {
                    if (prop->enums[e].value == val) {
                        const char *ename = prop->enums[e].name;
                        if (strcmp(ename, "Normal") == 0) orientation = 0;
                        else if (strcmp(ename, "Upside Down") == 0) orientation = 1;
                        else if (strcmp(ename, "Left Side Up") == 0) orientation = 2;
                        else if (strcmp(ename, "Right Side Up") == 0) orientation = 3;
                        else orientation = 0; /* e.g. "Unknown" */
                        matched_enum = true;
                        break;
                    }
                }
            }
            if (!matched_enum) {
                orientation = (val <= 3) ? (int)val : 0;
            }
            drmModeFreeProperty(prop);
            break;
        }
        drmModeFreeProperty(prop);
    }
    return orientation;
}

static int find_active_crtc(int fd, uint32_t *out_crtc_id, uint32_t *out_w,
                            uint32_t *out_h, uint32_t *out_vrefresh,
                            int *out_orientation, char *out_name, size_t name_sz,
                            int *out_is_external) {
    drmModeRes *res = drmModeGetResources(fd);
    if (!res) return -1;

    drmModePlaneRes *pres = drmModeGetPlaneResources(fd);

    uint32_t chosen_crtc = 0;
    uint32_t cw = 0, ch = 0, vref = 60;
    int orientation = 0;
    int is_ext = 0;
    char best_name[32] = "unknown";
    int best_score = -1;

    for (int i = 0; i < res->count_connectors; i++) {
        drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[i]);
        if (!conn) continue;
        if (conn->connector_type == DRM_MODE_CONNECTOR_WRITEBACK ||
            conn->connection != DRM_MODE_CONNECTED) {
            drmModeFreeConnector(conn);
            continue;
        }

        uint32_t crtc_id = resolve_connector_crtc_id(fd, conn);
        if (crtc_id != 0) {
            drmModeCrtc *crtc = drmModeGetCrtc(fd, crtc_id);
            if (crtc && crtc->mode_valid && crtc->width > 0 && crtc->height > 0 &&
                is_crtc_active(fd, crtc_id)) {
                int n_planes = count_active_planes_for_crtc(fd, pres, crtc_id);
                bool ext = !is_internal_connector(conn->connector_type);
                int score = (n_planes > 0 ? 100 : 0) + (ext ? 10 : 0);
                if (score > best_score) {
                    best_score = score;
                    chosen_crtc = crtc->crtc_id;
                    cw = crtc->width;
                    ch = crtc->height;
                    vref = crtc->mode.vrefresh ? crtc->mode.vrefresh : 60;
                    orientation = read_panel_orientation(fd, conn);
                    is_ext = ext ? 1 : 0;
                    snprintf(best_name, sizeof(best_name), "%s-%u",
                             connector_type_name(conn->connector_type),
                             conn->connector_type_id);
                }
            }
            if (crtc) drmModeFreeCrtc(crtc);
        }
        drmModeFreeConnector(conn);
    }

    if (pres) drmModeFreePlaneResources(pres);
    drmModeFreeResources(res);
    if (best_score < 0) return -1;

    *out_crtc_id = chosen_crtc;
    *out_w = cw;
    *out_h = ch;
    *out_vrefresh = vref;
    *out_orientation = orientation;
    if (out_is_external) *out_is_external = is_ext;
    if (out_name && name_sz > 0) {
        snprintf(out_name, name_sz, "%s", best_name);
    }
    return 0;
}

DrmCapture *drm_capture_open(void) {
    int chosen_fd = -1;
    int fallback_fd = -1;
    char chosen_path[32] = {0};
    char fallback_path[32] = {0};

    for (int idx = 0; idx < 4; idx++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/dri/card%d", idx);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;

        if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0 && idx == 0) {
            fprintf(stderr, "[drm] DRM_CLIENT_CAP_UNIVERSAL_PLANES failed on %s: %s\n",
                    path, strerror(errno));
        }
        if (drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0 && idx == 0) {
            fprintf(stderr, "[drm] DRM_CLIENT_CAP_ATOMIC failed on %s: %s\n",
                    path, strerror(errno));
        }

        uint32_t cid = 0, cw = 0, ch = 0, vr = 60;
        int ori = 0, ext = 0;
        char dname[32];
        if (find_active_crtc(fd, &cid, &cw, &ch, &vr, &ori, dname, sizeof(dname), &ext) == 0) {
            chosen_fd = fd;
            snprintf(chosen_path, sizeof(chosen_path), "%s", path);
            break;
        }
        if (fallback_fd < 0) {
            fallback_fd = fd;
            snprintf(fallback_path, sizeof(fallback_path), "%s", path);
        } else {
            close(fd);
        }
    }

    if (chosen_fd >= 0 && fallback_fd >= 0) {
        close(fallback_fd);
        fallback_fd = -1;
    }

    int final_fd = (chosen_fd >= 0) ? chosen_fd : fallback_fd;
    if (final_fd < 0) {
        fprintf(stderr, "[drm] failed to open /dev/dri/card0..3: %s\n", strerror(errno));
        return NULL;
    }

    DrmCapture *cap = calloc(1, sizeof(*cap));
    if (!cap) {
        close(final_fd);
        return NULL;
    }
    cap->fd = final_fd;
    /* Remember which card we picked so VAAPI can be pinned to its render node */
    snprintf(cap->card_path, sizeof(cap->card_path), "%s",
             (chosen_fd >= 0) ? chosen_path : fallback_path);
    return cap;
}

void drm_capture_close(DrmCapture *cap) {
    if (!cap) return;
    if (cap->fd >= 0) close(cap->fd);
    free(cap);
}

int drm_capture_probe(DrmCapture *cap, uint32_t *out_crtc_w, uint32_t *out_crtc_h,
                      uint32_t *out_vrefresh, int *out_orientation,
                      char *out_name, size_t name_sz, int *out_is_external) {
    if (!cap) return -1;
    uint32_t crtc_id = 0;
    return find_active_crtc(cap->fd, &crtc_id, out_crtc_w, out_crtc_h,
                            out_vrefresh, out_orientation, out_name, name_sz,
                            out_is_external);
}

static void close_gem_handle(int fd, uint32_t handle) {
    if (handle == 0) return;
    struct drm_gem_close gc;
    memset(&gc, 0, sizeof(gc));
    gc.handle = handle;
    drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gc);
}

static int cmp_planes_zpos(const void *a, const void *b) {
    const CapturedPlane *pa = (const CapturedPlane *)a;
    const CapturedPlane *pb = (const CapturedPlane *)b;
    /* Primary below everything else if zpos ties */
    if (pa->zpos != pb->zpos) return (pa->zpos < pb->zpos) ? -1 : 1;
    int ra = (pa->plane_type == 1) ? 0 : (pa->plane_type == 0 ? 1 : 2);
    int rb = (pb->plane_type == 1) ? 0 : (pb->plane_type == 0 ? 1 : 2);
    return ra - rb;
}

/*
 * KMS topology cache. A full re-probe (resources, connectors, encoders,
 * CRTC state and per-plane properties) costs dozens of ioctls; repeating
 * that on every captured frame makes the grab loop jittery under
 * compositor load and shows up as micro-stutters in the recording.
 * Plane geometry only changes on mode/plane reconfiguration, so refresh
 * the cache a few times per second and per frame only query the plane's
 * current FB assignment (drmModeGetPlane) plus GETFB2/PRIME.
 */
#define TOPO_REFRESH_NS 250000000ULL /* 250 ms */

typedef struct {
    uint32_t plane_id;
    int ptype;
    uint64_t zpos;
    uint64_t plane_rot;
    int64_t crtc_x, crtc_y;
    uint64_t crtc_w, crtc_h;
    int64_t src_x, src_y;
    uint64_t src_w, src_h;
} CachedPlane;

static struct {
    bool valid;
    uint64_t when_ns;
    uint32_t crtc_id;
    uint32_t crtc_w, crtc_h;
    uint32_t vrefresh;
    int orientation;
    int is_external;
    char name[32];
    int n_planes;
    CachedPlane planes[DECKREC_MAX_PLANES];
} g_topo;

static void topo_refresh(int fd) {
    uint32_t crtc_id = 0, cw = 0, ch = 0, vr = 60;
    int ori = 0, ext = 0;
    char name[32] = {0};
    if (find_active_crtc(fd, &crtc_id, &cw, &ch, &vr, &ori, name, sizeof(name), &ext) != 0) {
        g_topo.valid = false;
        return;
    }
    g_topo.when_ns = deckrec_mono_ns();
    g_topo.valid = true;
    g_topo.crtc_id = crtc_id;
    g_topo.crtc_w = cw;
    g_topo.crtc_h = ch;
    g_topo.vrefresh = vr;
    g_topo.orientation = ori;
    g_topo.is_external = ext;
    snprintf(g_topo.name, sizeof(g_topo.name), "%s", name);
    g_topo.n_planes = 0;

    drmModePlaneRes *pres = drmModeGetPlaneResources(fd);
    if (!pres) return;
    for (uint32_t i = 0; i < pres->count_planes && g_topo.n_planes < DECKREC_MAX_PLANES; i++) {
        drmModePlane *plane = drmModeGetPlane(fd, pres->planes[i]);
        if (!plane) continue;
        if (plane->crtc_id != crtc_id || plane->fb_id == 0) {
            drmModeFreePlane(plane);
            continue;
        }
        CachedPlane cp;
        memset(&cp, 0, sizeof(cp));
        cp.plane_id = plane->plane_id;
        cp.ptype = 1;
        cp.plane_rot = DRM_MODE_ROTATE_0;
        cp.crtc_w = cw;
        cp.crtc_h = ch;
        drmModeObjectProperties *props =
            drmModeObjectGetProperties(fd, plane->plane_id, DRM_MODE_OBJECT_PLANE);
        if (props) {
            for (uint32_t j = 0; j < props->count_props; j++) {
                drmModePropertyRes *pr = drmModeGetProperty(fd, props->props[j]);
                if (!pr) continue;
                uint64_t val = props->prop_values[j];
                if (strcmp(pr->name, "type") == 0) cp.ptype = (int)val;
                else if (strcmp(pr->name, "zpos") == 0) cp.zpos = val;
                else if (strcmp(pr->name, "rotation") == 0) cp.plane_rot = val;
                else if (strcmp(pr->name, "CRTC_X") == 0) cp.crtc_x = (int64_t)(int32_t)val;
                else if (strcmp(pr->name, "CRTC_Y") == 0) cp.crtc_y = (int64_t)(int32_t)val;
                else if (strcmp(pr->name, "CRTC_W") == 0) cp.crtc_w = val;
                else if (strcmp(pr->name, "CRTC_H") == 0) cp.crtc_h = val;
                else if (strcmp(pr->name, "SRC_X") == 0) cp.src_x = val;
                else if (strcmp(pr->name, "SRC_Y") == 0) cp.src_y = val;
                else if (strcmp(pr->name, "SRC_W") == 0) cp.src_w = val;
                else if (strcmp(pr->name, "SRC_H") == 0) cp.src_h = val;
                drmModeFreeProperty(pr);
            }
            drmModeFreeObjectProperties(props);
        }
        drmModeFreePlane(plane);
        if ((cp.plane_rot & DRM_MODE_ROTATE_MASK) == 0) cp.plane_rot |= DRM_MODE_ROTATE_0;
        g_topo.planes[g_topo.n_planes++] = cp;
    }
    drmModeFreePlaneResources(pres);
}

int drm_capture_grab(DrmCapture *cap, int include_overlays, int include_cursor,
                     CapturedFrame *out_frame) {
    memset(out_frame, 0, sizeof(*out_frame));
    if (!cap) return -1;

    uint64_t now_ns = deckrec_mono_ns();
    if (!g_topo.valid || now_ns - g_topo.when_ns >= TOPO_REFRESH_NS) {
        topo_refresh(cap->fd);
    }
    if (!g_topo.valid) return -1;

    out_frame->crtc_w = g_topo.crtc_w;
    out_frame->crtc_h = g_topo.crtc_h;
    out_frame->vrefresh = g_topo.vrefresh;
    out_frame->panel_orientation = g_topo.orientation;
    out_frame->is_external = g_topo.is_external;
    snprintf(out_frame->display_name, sizeof(out_frame->display_name), "%s", g_topo.name);

    bool saw_zero_handles = false;
    for (int i = 0; i < g_topo.n_planes && out_frame->num_planes < DECKREC_MAX_PLANES; i++) {
        const CachedPlane *tp = &g_topo.planes[i];
        drmModePlane *plane = drmModeGetPlane(cap->fd, tp->plane_id);
        if (!plane) continue;
        if (plane->crtc_id != g_topo.crtc_id || plane->fb_id == 0) {
            drmModeFreePlane(plane);
            continue;
        }

        int ptype = tp->ptype;
        uint64_t zpos = tp->zpos;
        uint64_t plane_rot = tp->plane_rot;
        int64_t crtc_x = tp->crtc_x, crtc_y = tp->crtc_y;
        uint64_t crtc_w = tp->crtc_w, crtc_h = tp->crtc_h;
        int64_t src_x = tp->src_x, src_y = tp->src_y;
        uint64_t src_w = tp->src_w, src_h = tp->src_h;

        if ((plane_rot & DRM_MODE_ROTATE_MASK) == 0) {
            plane_rot |= DRM_MODE_ROTATE_0;
        }

        if ((ptype == 0 && !include_overlays) || (ptype == 2 && !include_cursor) ||
            crtc_w == 0 || crtc_h == 0) {
            drmModeFreePlane(plane);
            continue;
        }

        drmModeFB2 *fb2 = drmModeGetFB2(cap->fd, plane->fb_id);
        if (!fb2) {
            drmModeFreePlane(plane);
            continue;
        }

        CapturedPlane cp;
        memset(&cp, 0, sizeof(cp));
        for (int k = 0; k < DECKREC_MAX_DMABUF_PLANES; k++) cp.fds[k] = -1;
        cp.fourcc = fb2->pixel_format;
        cp.fb_w = fb2->width;
        cp.fb_h = fb2->height;
        cp.zpos = zpos;
        cp.plane_rotation = plane_rot;
        cp.plane_type = ptype;
        cp.is_opaque = (ptype == 1);

        if (fb2->width > 0 && fb2->height > 0) {
            float sx = (float)(src_x >> 16);
            float sy = (float)(src_y >> 16);
            float sw = (src_w > 0) ? (float)(src_w >> 16) : (float)fb2->width;
            float sh = (src_h > 0) ? (float)(src_h >> 16) : (float)fb2->height;
            cp.src_x = sx / (float)fb2->width;
            cp.src_y = sy / (float)fb2->height;
            cp.src_w = sw / (float)fb2->width;
            cp.src_h = sh / (float)fb2->height;
        }
        cp.crtc_x = (float)crtc_x / (float)out_frame->crtc_w;
        cp.crtc_y = (float)crtc_y / (float)out_frame->crtc_h;
        cp.crtc_w = (float)crtc_w / (float)out_frame->crtc_w;
        cp.crtc_h = (float)crtc_h / (float)out_frame->crtc_h;

        bool export_ok = true;
        uint32_t unique_handles[DECKREC_MAX_DMABUF_PLANES] = {0};
        int unique_fds[DECKREC_MAX_DMABUF_PLANES] = {-1, -1, -1, -1};
        int n_unique = 0;

        for (int k = 0; k < DECKREC_MAX_DMABUF_PLANES; k++) {
            uint32_t h = fb2->handles[k];
            if (h == 0) {
                /*
                 * Recent DRM kernels zero GETFB2 GEM handles for clients that
                 * are neither DRM master nor CAP_SYS_ADMIN (anti-handle-leak
                 * hardening). Without a handle we cannot PRIME-export the
                 * plane. Remember it and surface the reason below only if the
                 * whole grab ends up empty, instead of recording black.
                 */
                saw_zero_handles = true;
                break;
            }
            cp.num_planes = k + 1;
            cp.offsets[k] = fb2->offsets[k];
            cp.pitches[k] = fb2->pitches[k];
            cp.modifiers[k] = fb2->modifier;

            int found_fd = -1;
            for (int u = 0; u < n_unique; u++) {
                if (unique_handles[u] == h) {
                    found_fd = dup(unique_fds[u]);
                    break;
                }
            }
            if (found_fd < 0) {
                if (drmPrimeHandleToFD(cap->fd, h, DRM_CLOEXEC, &found_fd) != 0) {
                    export_ok = false;
                    break;
                }
                unique_handles[n_unique] = h;
                unique_fds[n_unique] = found_fd;
                n_unique++;
                cp.fds[k] = dup(found_fd);
                if (cp.fds[k] < 0) {
                    export_ok = false;
                    break;
                }
            } else {
                cp.fds[k] = found_fd;
            }
        }

        for (int u = 0; u < n_unique; u++) {
            if (unique_fds[u] >= 0) close(unique_fds[u]);
            close_gem_handle(cap->fd, unique_handles[u]);
        }

        drmModeFreeFB2(fb2);
        drmModeFreePlane(plane);

        if (export_ok && cp.num_planes > 0) {
            out_frame->planes[out_frame->num_planes++] = cp;
        } else {
            for (int k = 0; k < DECKREC_MAX_DMABUF_PLANES; k++) {
                if (cp.fds[k] >= 0) close(cp.fds[k]);
            }
        }
    }

    if (out_frame->num_planes == 0 && saw_zero_handles) {
        static bool zero_handle_warned = false;
        if (!zero_handle_warned) {
            zero_handle_warned = true;
            fprintf(stderr,
                    "[drm] GETFB2 returned zero GEM handles: this kernel only "
                    "fills handles for DRM master or CAP_SYS_ADMIN clients, so "
                    "plane capture yields nothing. Fix: "
                    "sudo setcap cap_sys_admin+ep <path-to-deckrec-engine>. "
                    "Further occurrences are suppressed.\n");
        }
        return -1;
    }

    if (out_frame->num_planes > 1) {
        qsort(out_frame->planes, (size_t)out_frame->num_planes, sizeof(CapturedPlane), cmp_planes_zpos);
    }
    return (out_frame->num_planes > 0) ? 0 : -1;
}

void drm_capture_release_frame(CapturedFrame *frame) {
    if (!frame) return;
    for (int i = 0; i < frame->num_planes; i++) {
        for (int k = 0; k < DECKREC_MAX_DMABUF_PLANES; k++) {
            if (frame->planes[i].fds[k] >= 0) {
                close(frame->planes[i].fds[k]);
                frame->planes[i].fds[k] = -1;
            }
        }
    }
    frame->num_planes = 0;
}
