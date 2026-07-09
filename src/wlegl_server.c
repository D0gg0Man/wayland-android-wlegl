#define _GNU_SOURCE
#include <glib.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <unistd.h>
#include <wayland-server.h>

#define LOG(fmt, ...) g_debug("wlegl_server: " fmt, ##__VA_ARGS__)
static int bridge_dbg(void) { static int v=-1; if(v<0) v=!!getenv("WLEGL_BRIDGE_DEBUG"); return v; }
#define BLOG(fmt, ...) do { if (bridge_dbg()) fprintf(stderr, "wlegl_bridge: " fmt "\n", ##__VA_ARGS__); } while (0)

typedef void* (*server_wlegl_create_t)(struct wl_display*);

static int is_target_compositor(void) {
    char buf[256] = {0};
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n < 0) return 0;
    buf[n] = '\0';
    /* Inject android_wlegl into gnome-shell (GL import) and KWin (software
     * shm-bridge below). Never phoc/wlroots (it has its own). */
    return strstr(buf, "gnome-shell") != NULL || strstr(buf, "kwin_wayland") != NULL;
}

/* -------- android_wlegl -> wl_shm bridge (software KWin) --------------------
 * KWin's QPainter backend can only composite wl_shm buffers. libhybris's
 * server_wlegl wraps a client's Mali/gralloc buffer in a plain wl_buffer that
 * KWin can't read. We intercept the wl_shm_buffer_* accessor family so that,
 * for those android_wlegl buffers, KWin sees a synthetic wl_shm_buffer backed
 * by the gralloc buffer CPU-mapped via hybris_gralloc_lock. Active only when
 * WLEGL_SHM_BRIDGE is set (KWin harness); a no-op for gnome-shell (GL import).
 *
 * server_wlegl_buffer layout (plain struct, server_wlegl_buffer.h):
 *   +0  wl_resource *resource ; +8 server_wlegl *wlegl ; +16 RemoteWindowBuffer *buf
 * RemoteWindowBuffer : BaseNativeWindowBuffer (virtual dtor -> vtable@+0)
 *   : ANativeWindowBuffer @ +8; within ANWB: width@56 height@60 stride@64
 *     format@68 handle@96  ==> from RemoteWindowBuffer*: +64/+68/+72/+76/+104
 */
typedef const struct native_handle { int version; int numFds; int numInts; int data[0]; } *hy_buffer_handle_t;

#define ANWB_OFF     8
#define OFF_WIDTH   (ANWB_OFF + 56)
#define OFF_HEIGHT  (ANWB_OFF + 60)
#define OFF_STRIDE  (ANWB_OFF + 64)
#define OFF_FORMAT  (ANWB_OFF + 68)
#define OFF_HANDLE  (ANWB_OFF + 96)

static int bridge_enabled(void) { static int v=-1; if(v<0) v=!!getenv("WLEGL_SHM_BRIDGE"); return v; }

/* read gralloc handle+dims from a server_wlegl_buffer user_data pointer */
static hy_buffer_handle_t awlegl_handle(void *user_data, int *w, int *h, int *stride, int *fmt) {
    if (!user_data) return NULL;
    char *buf = *(char **)((char*)user_data + 16);   /* RemoteWindowBuffer* */
    if (!buf) return NULL;
    hy_buffer_handle_t hnd = *(hy_buffer_handle_t*)(buf + OFF_HANDLE);
    if (w)      *w      = *(int*)(buf + OFF_WIDTH);
    if (h)      *h      = *(int*)(buf + OFF_HEIGHT);
    if (stride) *stride = *(int*)(buf + OFF_STRIDE);
    if (fmt)    *fmt    = *(int*)(buf + OFF_FORMAT);
    return hnd;
}
static int handle_looks_valid(hy_buffer_handle_t h) {
    if (!h || ((uintptr_t)h & 7) || (uintptr_t)h < 0x10000) return 0;
    if (h->version != (int)sizeof(struct native_handle)) return 0;   /* == 12 */
    if (h->numFds < 0 || h->numFds > 16) return 0;
    if (h->numInts < 0 || h->numInts > 256) return 0;
    return 1;
}

/* ---- gralloc CPU lock (libgralloc.so) ---- */
#define GRALLOC_USAGE_SW_READ_OFTEN 0x00000003
typedef int (*gralloc_lock_t)(hy_buffer_handle_t, int, int, int, int, int, void**);
static gralloc_lock_t g_gralloc_lock = NULL;
static void load_gralloc(void) {
    if (g_gralloc_lock) return;
    void *lib = dlopen("libgralloc.so", RTLD_NOW|RTLD_NOLOAD);
    if (!lib) lib = dlopen("libgralloc.so", RTLD_NOW);
    if (lib) g_gralloc_lock = (gralloc_lock_t)dlsym(lib, "hybris_gralloc_lock");
}

/* ---- synthetic wl_shm_buffer backed by a gralloc CPU mapping ---- */
/* wl_shm format fourccs (only the ones we emit) */
#define WLSHM_ARGB8888 0
#define WLSHM_XRGB8888 1
#define WLSHM_ABGR8888 0x34324241
#define WLSHM_XBGR8888 0x34324258

struct shim_sb {
    struct wl_resource *res;
    void *vaddr;
    hy_buffer_handle_t handle;
    int32_t width, height, stride_px;
    uint32_t shm_format;
    int used;
};
#define MAX_SB 64
static struct shim_sb g_sb[MAX_SB];
static int is_shim_sb(const void *p) {
    return p >= (void*)&g_sb[0] && p < (void*)&g_sb[MAX_SB];
}
static uint32_t map_shm_format(int gralloc_fmt) {
    const char *ov = getenv("WLEGL_SHM_FORMAT");   /* experiment/override */
    if (ov) return (uint32_t)strtoul(ov, NULL, 0);
    switch (gralloc_fmt) {
        case 1:  return WLSHM_ABGR8888;   /* HAL RGBA_8888: bytes R,G,B,A */
        case 2:  return WLSHM_XBGR8888;   /* HAL RGBX_8888 */
        case 5:  return WLSHM_ARGB8888;   /* HAL BGRA_8888: bytes B,G,R,A */
        default: return WLSHM_ARGB8888;
    }
}
/* Returns a locked synthetic shm buffer for a tracked android_wlegl resource,
 * or NULL if the buffer can't be validated+mapped (KWin then sees no shm buffer
 * and simply skips it — never a crash on a bad pointer). */
static struct shim_sb *sb_get_or_create(struct wl_resource *res, void *data) {
    for (int i=0;i<MAX_SB;i++) if (g_sb[i].used && g_sb[i].res==res) return &g_sb[i];
    if (!data) return NULL;
    int w=0,h=0,st=0,fmt=0;
    hy_buffer_handle_t hnd = awlegl_handle(data, &w,&h,&st,&fmt);
    if (!handle_looks_valid(hnd) || w<=0 || h<=0 || st<=0) {
        BLOG("sb_create res=%p REJECT (handle/dims invalid: %dx%d st=%d hnd=%p)", (void*)res,w,h,st,(void*)hnd);
        return NULL;
    }
    load_gralloc();
    if (!g_gralloc_lock) { BLOG("sb_create res=%p REJECT (no hybris_gralloc_lock)", (void*)res); return NULL; }
    void *vaddr = NULL;
    int rc = g_gralloc_lock(hnd, GRALLOC_USAGE_SW_READ_OFTEN, 0, 0, w, h, &vaddr);
    if (rc != 0 || !vaddr) { BLOG("sb_create res=%p REJECT (gralloc_lock rc=%d vaddr=%p)", (void*)res, rc, vaddr); return NULL; }
    for (int i=0;i<MAX_SB;i++) if (!g_sb[i].used) {
        g_sb[i].used=1; g_sb[i].res=res; g_sb[i].vaddr=vaddr; g_sb[i].handle=hnd;
        g_sb[i].width=w; g_sb[i].height=h; g_sb[i].stride_px=st;
        g_sb[i].shm_format=map_shm_format(fmt);
        BLOG("sb_create res=%p OK %dx%d stride=%d gfmt=%d shmfmt=0x%x vaddr=%p",
             (void*)res, w,h,st,fmt, g_sb[i].shm_format, vaddr);
        return &g_sb[i];
    }
    return NULL;
}

/* Detect a libhybris server_wlegl_buffer wl_resource: its user_data is a
 * server_wlegl_buffer whose first field (->resource) points back at itself.
 * That, plus wl_buffer class + a valid embedded native_handle, is a robust
 * signature (checked only after real wl_shm_buffer_get returned NULL). */
static void *awlegl_userdata(struct wl_resource *resource) {
    const char *cls = wl_resource_get_class(resource);
    if (!cls || strcmp(cls, "wl_buffer") != 0) return NULL;
    void *ud = wl_resource_get_user_data(resource);
    if (!ud || *(void **)ud != (void *)resource) return NULL;
    return ud;
}

/* ---- wl_shm_buffer_* accessor interposers ----
 * For an android_wlegl buffer these make KWin see a CPU-mapped shm buffer;
 * for every other resource they forward to the real libwayland impl. */
struct wl_shm_buffer *wl_shm_buffer_get(struct wl_resource *resource) {
    static struct wl_shm_buffer *(*real)(struct wl_resource*);
    if (!real) real = dlsym(RTLD_NEXT, "wl_shm_buffer_get");
    struct wl_shm_buffer *r = real(resource);
    if (r || !bridge_enabled() || !resource) return r;
    static unsigned long calls=0, hits=0; calls++;
    void *ud = awlegl_userdata(resource);
    if (bridge_dbg() && (calls % 240 == 1))
        BLOG("shm_buffer_get call #%lu res=%p android_wlegl=%d", calls, (void*)resource, ud?1:0);
    if (!ud) return NULL;
    struct shim_sb *sb = sb_get_or_create(resource, ud);   /* NULL if unmappable */
    if (bridge_dbg() && sb && hits++ < 4) BLOG("shm_buffer_get -> synthetic sb=%p for res=%p", (void*)sb, (void*)resource);
    return (struct wl_shm_buffer *)sb;
}
void *wl_shm_buffer_get_data(struct wl_shm_buffer *b) {
    if (is_shim_sb(b)) return ((struct shim_sb*)b)->vaddr;
    static void *(*real)(struct wl_shm_buffer*);
    if (!real) real = dlsym(RTLD_NEXT, "wl_shm_buffer_get_data");
    return real(b);
}
int32_t wl_shm_buffer_get_stride(const struct wl_shm_buffer *b) {
    if (is_shim_sb(b)) return ((const struct shim_sb*)b)->stride_px * 4;
    static int32_t (*real)(const struct wl_shm_buffer*);
    if (!real) real = dlsym(RTLD_NEXT, "wl_shm_buffer_get_stride");
    return real(b);
}
int32_t wl_shm_buffer_get_width(const struct wl_shm_buffer *b) {
    if (is_shim_sb(b)) return ((const struct shim_sb*)b)->width;
    static int32_t (*real)(const struct wl_shm_buffer*);
    if (!real) real = dlsym(RTLD_NEXT, "wl_shm_buffer_get_width");
    return real(b);
}
int32_t wl_shm_buffer_get_height(const struct wl_shm_buffer *b) {
    if (is_shim_sb(b)) return ((const struct shim_sb*)b)->height;
    static int32_t (*real)(const struct wl_shm_buffer*);
    if (!real) real = dlsym(RTLD_NEXT, "wl_shm_buffer_get_height");
    return real(b);
}
uint32_t wl_shm_buffer_get_format(const struct wl_shm_buffer *b) {
    if (is_shim_sb(b)) return ((const struct shim_sb*)b)->shm_format;
    static uint32_t (*real)(const struct wl_shm_buffer*);
    if (!real) real = dlsym(RTLD_NEXT, "wl_shm_buffer_get_format");
    return real(b);
}
void wl_shm_buffer_begin_access(struct wl_shm_buffer *b) {
    if (is_shim_sb(b)) return;
    static void (*real)(struct wl_shm_buffer*);
    if (!real) real = dlsym(RTLD_NEXT, "wl_shm_buffer_begin_access");
    real(b);
}
void wl_shm_buffer_end_access(struct wl_shm_buffer *b) {
    if (is_shim_sb(b)) return;
    static void (*real)(struct wl_shm_buffer*);
    if (!real) real = dlsym(RTLD_NEXT, "wl_shm_buffer_end_access");
    real(b);
}
/* newer thread-safe access API (KWin 6 may use these instead of begin/end) */
struct wl_shm_pool *wl_shm_buffer_ref_pool(struct wl_shm_buffer *b) {
    if (is_shim_sb(b)) return (struct wl_shm_pool *)b;   /* dummy; unref no-ops */
    static struct wl_shm_pool *(*real)(struct wl_shm_buffer*);
    if (!real) real = dlsym(RTLD_NEXT, "wl_shm_buffer_ref_pool");
    return real(b);
}
void wl_shm_pool_unref(struct wl_shm_pool *pool) {
    if (is_shim_sb(pool)) return;
    static void (*real)(struct wl_shm_pool*);
    if (!real) real = dlsym(RTLD_NEXT, "wl_shm_pool_unref");
    real(pool);
}
/* ------------------------------------------------------------------------- */

struct wl_display *wl_display_create(void) {
    typedef struct wl_display* (*fn_t)(void);
    fn_t real = dlsym(RTLD_NEXT, "wl_display_create");
    struct wl_display *dpy = real();
    if (dpy && is_target_compositor()) {
        void *lib = dlopen("libhybris-platformcommon.so", RTLD_NOW|RTLD_NOLOAD);
        if (!lib) lib = dlopen("libhybris-platformcommon.so", RTLD_NOW);
        if (lib) {
            server_wlegl_create_t create = dlsym(lib, "_Z19server_wlegl_createP10wl_display");
            if (create) {
                void *wlegl = create(dpy);
                LOG("android_wlegl injected into display: %p", wlegl);
            } else {
                LOG("server_wlegl_create not found in libhybris-platformcommon");
            }
        } else {
            LOG("libhybris-platformcommon not found: %s", dlerror());
        }
    }
    return dpy;
}
