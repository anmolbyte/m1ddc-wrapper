/*
 * m1ddc_gui.c — Ultra-lightweight pure-C macOS GUI & Global Hotkey wrapper for m1ddc.
 *
 * Design highlights:
 * - Zero polling timers: 0% CPU / 0% GPU when idle in the menu bar.
 * - Direct in-process DDC/CI via libm1ddc.a + Apple internal/HID display fallback via DisplayServices.
 * - SmartTaskbar++ brightness engine: optimistic target coalescing, single background worker
 *   thread, per-monitor 30 ms I2C pacing, generation invalidation on hotplug, 2s read cache for
 *   relative contrast/volume adjustments, VCP max scaling, and stale handle reacquisition.
 * - Persistent monitor identity (EDID vendor/model/alphanumeric serial + CG UUID fallbacks):
 *   shortcuts and nicknames remain bound across tandem unplug/replug, port swaps, and clamshell mode.
 * - Carbon RegisterEventHotKey (with kEventHotKeyExclusive conflict detection) + shared-shortcut
 *   multi-rule dispatch; requires no Accessibility/Input Monitoring permissions.
 * - Single-file architecture (compile with -DM1DDC_GUI_TEST for unit & concurrency tests).
 */

#define _DARWIN_C_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <mach-o/dyld.h>

#include <objc/objc.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <Carbon/Carbon.h>
#include <dispatch/dispatch.h>

/* Bridge NSString * fields in libm1ddc.h cleanly in pure C (same pointer ABI as id). */
typedef struct objc_object NSString;
#include "libm1ddc.h"

/* ============================================================================
 * SECTION 1: Constants, Types, and Low-Level Pure-C ObjC Runtime Helpers
 * ============================================================================ */

#define APP_NAME            "m1ddc Wrapper"
#define APP_BUNDLE_ID       "com.anmolbyte.m1ddc-wrapper"
#define APP_VERSION         "1.0.0"
#define IPC_PORT_NAME       "com.anmolbyte.m1ddc-wrapper.ipc"

#define MAX_APP_MONITORS    32
#define MAX_KNOWN_MONITORS  64
#define MAX_SHORTCUT_RULES  128
#define MAX_APP_PRESETS          32
#define MAX_SCHEDULE_RULES       32
#define MAX_MENU_SLIDER_RULES    64
#define MAX_CUSTOM_GAMMA_FILTERS 16
#define MAX_PRESET_TRIGGERS      64
#define GAMMA_FILTER_CUSTOM_BASE 100

enum {
    SLIDER_BRIGHTNESS = (1U << 0),
    SLIDER_CONTRAST   = (1U << 1),
    SLIDER_VOLUME     = (1U << 2),
    SLIDER_RED        = (1U << 3),
    SLIDER_GREEN      = (1U << 4),
    SLIDER_BLUE       = (1U << 5),
    SLIDER_GAMMA_DIM  = (1U << 6)
};

typedef enum {
    GAMMA_FILTER_NONE        = 0,
    GAMMA_FILTER_DARKROOM    = 1,
    GAMMA_FILTER_INVERT      = 2,
    GAMMA_FILTER_WARM_EMBER  = 3,
    GAMMA_FILTER_WARM_CANDLE = 4,
    GAMMA_FILTER_MOVIE       = 5,
    GAMMA_FILTER_COUNT       = 6
} GammaFilterMode;

#define VCP_LUMINANCE       LUMINANCE
#define VCP_CONTRAST        CONTRAST
#define VCP_VOLUME          VOLUME
#define VCP_MUTE            MUTE
#define VCP_INPUT           INPUT
#define VCP_POWER_MODE      STANDBY
#define VCP_RED             RED
#define VCP_GREEN           GREEN
#define VCP_BLUE            BLUE

/* AppKit constants verified from macOS SDK */
enum {
    AK_WinTitled         = 1,
    AK_WinClosable       = 2,
    AK_WinMiniaturizable = 4,
    AK_WinResizable      = 8,
    AK_BackingBuffered   = 2,
    AK_PolicyRegular     = 0,
    AK_PolicyAccessory   = 1,
    AK_EventKeyDown      = 10,
    AK_EventKeyUp        = 11,
    AK_EventFlagsChanged = 12,
    AK_ModShift          = 0x20000UL,
    AK_ModControl        = 0x40000UL,
    AK_ModOption         = 0x80000UL,
    AK_ModCommand        = 0x100000UL,
    AK_ModMask           = 0xffff0000UL,
    AK_BtnMomentaryLight = 0,
    AK_BtnSwitch         = 3,
    AK_BezelRounded      = 1,
    AK_CtrlSizeSmall     = 1,
    AK_BoxCustom         = 4,
    AK_AlignCenter       = 1,
    AK_AlignRight        = 2,
    AK_LineTruncTail     = 4,
    AK_StateOff          = 0,
    AK_StateOn           = 1,
    AK_ModalOK           = 1,
    AK_AlertFirstBtn     = 1000,
    AK_AlertWarning      = 0,
    AK_ViewMinXMargin    = 1,
    AK_ViewWidthSizable  = 2,
    AK_ViewMaxXMargin    = 4,
    AK_ViewHeightSizable = 16,
    AK_ViewMinYMargin    = 8,
    AK_ViewMaxYMargin    = 32,
    AK_NoBorder          = 0,
    AK_NoTitle           = 0,
    AK_FocusRingNone     = 1,
    AK_ImageOnly         = 1,
    AK_ImageScaleNone    = 2
};

#define AK_FONT_REGULAR     0.0
#define AK_FONT_MEDIUM      0.23
#define AK_FONT_SEMIBOLD    0.30
#define AK_FONT_BOLD        0.40

typedef enum {
    DDC_FEATURE_BRIGHTNESS = 0,
    DDC_FEATURE_CONTRAST   = 1,
    DDC_FEATURE_VOLUME     = 2,
    DDC_FEATURE_POWER_MODE = 3,
    DDC_FEATURE_MUTE       = 4,
    DDC_FEATURE_INPUT      = 5,
    DDC_FEATURE_RED        = 6,
    DDC_FEATURE_GREEN      = 7,
    DDC_FEATURE_BLUE       = 8,
    DDC_FEATURE_GAMMA_DIM  = 9
} DdcFeatureType;

typedef enum {
    SHORTCUT_INCREASE = 0,
    SHORTCUT_DECREASE = 1,
    SHORTCUT_SET_TO   = 2,
    SHORTCUT_TOGGLE   = 3
} ShortcutAction;

typedef struct {
    char id[64];
    char accelerator[128];
    char target_monitor_id[128];
    DdcFeatureType feature;
    ShortcutAction action;
    int value;
    char unit[16];
    bool enabled;
    /* Runtime status (not serialized) */
    bool is_registered;
    bool is_valid;
    bool is_shared;
    uint32_t hotkey_id;
} BrightnessShortcutRule;

typedef struct {
    char hardware_id[128];
    char legacy_id[128];
    char cg_uuid[64];
    char edid_uuid[64];
    char alph_num_serial[64];
    char io_location[256];
    uint32_t vendor;
    uint32_t model;
    uint32_t serial;
    char device_name[128];
    char system_model_name[128];
    char nickname[64];
    char display_name[128];
    bool is_internal;
    int last_brightness;
    uint32_t enabled_sliders;
    int gamma_filter;
    int gamma_dim_pct;
    char first_seen[64];
    char last_seen[64];
} KnownMonitorEntry;

typedef struct {
    char id[64];
    char bundle_id[128];
    char app_name[128];
    char target_monitor_id[128];
    int brightness;     /* -1 = unchanged, 0..100 */
    int contrast;       /* -1 = unchanged, 0..100 */
    int volume;         /* -1 = unchanged, 0..100 */
    int red;            /* -1 = unchanged, 0..100 */
    int green;          /* -1 = unchanged, 0..100 */
    int blue;           /* -1 = unchanged, 0..100 */
    int gamma_filter;   /* -1 = unchanged, 0..GAMMA_FILTER_COUNT-1 */
    bool disable_night_shift;
    bool enabled;
} AppPresetRule;

typedef struct {
    char id[64];
    int hour;           /* 0..23 */
    int minute;         /* 0..59 */
    uint8_t days_mask;  /* bit 0=Sun..6=Sat, 0x7F=every day */
    char target_monitor_id[128];
    int brightness;     /* -1 = unchanged, 0..100 */
    int contrast;       /* -1 = unchanged, 0..100 */
    int gamma_filter;   /* -1 = unchanged, 0..GAMMA_FILTER_COUNT-1 */
    char preset_id[64]; /* optional: trigger an existing preset instead of custom values */
    bool enabled;
} DdcScheduleRule;

typedef struct {
    char id[64];
    char target_monitor_id[128];
    int feature; /* DDC_FEATURE_BRIGHTNESS, CONTRAST, VOLUME, RED, GREEN, BLUE, GAMMA_DIM */
} MenuSliderRule;

typedef struct {
    char id[64];
    char name[48];
    int red_pct;    /* 0..100 */
    int green_pct;  /* 0..100 */
    int blue_pct;   /* 0..100 */
    int gamma_x100; /* 50..300 (0.50..3.00) */
    bool invert;
} CustomGammaFilter;

typedef struct {
    char id[64];
    char preset_id[64];
    int type;           /* 0 = App Activates, 1 = Scheduled Time */
    char bundle_id[128];
    char app_name[128];
    int hour;           /* 0..23 */
    int minute;         /* 0..59 */
    uint8_t days_mask;  /* bit 0=Sun..6=Sat, 0x7F=every day */
    bool enabled;
} PresetTrigger;

typedef struct {
    int ddc_read_wait_ms;
    bool start_on_login;
    bool enable_system_color_filters;
    bool show_default_brightness_sliders;
    int left_click_action;    /* 0=Popout Menu, 1=None, 2=Toggle Gamma Curve, 3=Toggle Grayscale, 4=Toggle Preset */
    int left_click_gamma;     /* 0=Last Used, 1..5=built-in, 100+i=custom */
    char left_click_preset_id[64];
    int right_click_action;   /* 0=Popout Menu, 1=None, 2=Toggle Gamma Curve, 3=Toggle Grayscale, 4=Toggle Preset */
    int right_click_gamma;    /* 0=Last Used, 1..5=built-in, 100+i=custom */
    char right_click_preset_id[64];
    int last_gamma_filter;    /* Last non-None gamma mode applied (default DARKROOM) */
    BrightnessShortcutRule shortcuts[MAX_SHORTCUT_RULES];
    int shortcut_count;
    KnownMonitorEntry known_monitors[MAX_KNOWN_MONITORS];
    int known_monitor_count;
    AppPresetRule app_presets[MAX_APP_PRESETS];
    int app_preset_count;
    DdcScheduleRule schedules[MAX_SCHEDULE_RULES];
    int schedule_count;
    MenuSliderRule menu_sliders[MAX_MENU_SLIDER_RULES];
    int menu_slider_count;
    CustomGammaFilter custom_gammas[MAX_CUSTOM_GAMMA_FILTERS];
    int custom_gamma_count;
    PresetTrigger triggers[MAX_PRESET_TRIGGERS];
    int trigger_count;
} AppSettings;

typedef struct {
    char hardware_id[128];
    char legacy_id[128];
    char cg_uuid[64];
    char edid_uuid[64];
    char alph_num_serial[64];
    char io_location[256];
    uint32_t vendor;
    uint32_t model;
    uint32_t serial;
    uint64_t registry_id;
    CGDirectDisplayID display_id;
    DDCTransport ddc;
    bool is_internal;
    bool uses_display_services;
    bool is_inactive_input;
    bool has_ddc_read;
    bool ddc_unavailable;
    char ddc_error[128];
    char device_name[128];
    char model_name[128];
    char nickname[64];
    char display_name[128];
    int current_brightness;
    int min_brightness;
    int max_brightness;
    uint32_t enabled_sliders;
    uint32_t extra_unavail_mask;
    int current_contrast;
    int current_volume;
    int current_red;
    int current_green;
    int current_blue;
    int gamma_filter;
    int gamma_dim_pct;
} MonitorInfo;

typedef struct {
    char hardware_id[128];
    char legacy_id[128];
    char device_name[128];
    char system_model_name[128];
    char nickname[64];
    char display_name[128];
    bool is_internal;
    bool uses_display_services;
    bool is_connected;
    bool is_inactive_input;
    bool ddc_unavailable;
    char ddc_error[128];
    int current_brightness;
    uint32_t enabled_sliders;
    uint32_t extra_unavail_mask;
    int current_contrast;
    int current_volume;
    int current_red;
    int current_green;
    int current_blue;
    int gamma_filter;
    int gamma_dim_pct;
    char last_seen[64];
} KnownMonitorView;

/* ObjC message dispatch typed wrappers (strict C11 arm64 ABI) */
static inline SEL S(const char *name) { return sel_registerName(name); }
static inline id C(const char *name) { return (id)objc_getClass(name); }

#define SEND(ret, obj, sel, ...) (((ret (*)(id, SEL, ...))(void *)objc_msgSend)((id)(obj), (sel), ##__VA_ARGS__))
static inline id msg0(id o, const char *s) { return ((id (*)(id, SEL))(void *)objc_msgSend)(o, S(s)); }
static inline void vmsg0(id o, const char *s) { ((void (*)(id, SEL))(void *)objc_msgSend)(o, S(s)); }

static const char *ns_utf8(id nsstr) {
    if (!nsstr) return "";
    const char *p = ((const char *(*)(id, SEL))(void *)objc_msgSend)(nsstr, S("UTF8String"));
    return p ? p : "";
}

static id pool_push(void) {
    return msg0(msg0(C("NSAutoreleasePool"), "alloc"), "init");
}

static void pool_pop(id pool) {
    if (pool) vmsg0(pool, "drain");
}

#ifndef M1DDC_GUI_TEST
static inline id msg1_id(id o, const char *s, id a) { return ((id (*)(id, SEL, id))(void *)objc_msgSend)(o, S(s), a); }
static inline id msg1_cstr(id o, const char *s, const char *a) { return ((id (*)(id, SEL, const char *))(void *)objc_msgSend)(o, S(s), a); }
static inline id msg1_rect(id o, const char *s, CGRect r) { return ((id (*)(id, SEL, CGRect))(void *)objc_msgSend)(o, S(s), r); }
static inline void vmsg1_id(id o, const char *s, id a) { ((void (*)(id, SEL, id))(void *)objc_msgSend)(o, S(s), a); }
static inline void vmsg1_bool(id o, const char *s, BOOL b) { ((void (*)(id, SEL, BOOL))(void *)objc_msgSend)(o, S(s), b); }
static inline void vmsg1_int(id o, const char *s, long v) { ((void (*)(id, SEL, long))(void *)objc_msgSend)(o, S(s), v); }
static inline void vmsg1_uint(id o, const char *s, unsigned long v) { ((void (*)(id, SEL, unsigned long))(void *)objc_msgSend)(o, S(s), v); }
static inline void vmsg1_dbl(id o, const char *s, double v) { ((void (*)(id, SEL, double))(void *)objc_msgSend)(o, S(s), v); }
static inline void vmsg1_sel(id o, const char *s, SEL a) { ((void (*)(id, SEL, SEL))(void *)objc_msgSend)(o, S(s), a); }
static inline void vmsg1_rect(id o, const char *s, CGRect r) { ((void (*)(id, SEL, CGRect))(void *)objc_msgSend)(o, S(s), r); }
static inline long imsg0(id o, const char *s) { return ((long (*)(id, SEL))(void *)objc_msgSend)(o, S(s)); }
static inline unsigned long umsg0(id o, const char *s) { return ((unsigned long (*)(id, SEL))(void *)objc_msgSend)(o, S(s)); }
static inline BOOL bmsg0(id o, const char *s) { return ((BOOL (*)(id, SEL))(void *)objc_msgSend)(o, S(s)); }
static inline CGRect rmsg0(id o, const char *s) { return ((CGRect (*)(id, SEL))(void *)objc_msgSend)(o, S(s)); }
static inline CGSize szmsg1_id(id o, const char *s, id a) { return ((CGSize (*)(id, SEL, id))(void *)objc_msgSend)(o, S(s), a); }

static id ns_str(const char *utf8) {
    return msg1_cstr(C("NSString"), "stringWithUTF8String:", utf8 ? utf8 : "");
}
#endif

/* ============================================================================
 * SECTION 2: Utility Helpers & Logging
 * ============================================================================ */

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strnlen(src, cap - 1);
    if (n > 0) memcpy(dst, src, n);
    dst[n] = '\0';
}

static void trim_inplace(char *s) {
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
}

static void sanitize_id(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '_' || c == '-') {
            out[j++] = (char)c;
        }
    }
    out[j] = '\0';
}

static void format_now_utc_iso(char *out, size_t cap) {
    if (!out || cap == 0) return;
    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02dZ",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
}

static void generate_rule_id(char *out, size_t cap) {
    if (!out || cap == 0) return;
    uint32_t r1 = arc4random();
    uint32_t r2 = arc4random();
    uint32_t r3 = arc4random();
    snprintf(out, cap, "rule-%08x-%08x-%08x", r1, r2, r3);
}

static bool mkdir_p(const char *path) {
    if (!path || !*path) return false;
    char tmp[1024];
    copy_str(tmp, sizeof(tmp), path);
    size_t len = strlen(tmp);
    if (len > 1 && tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
            *p = '/';
        }
    }
    return (mkdir(tmp, 0755) == 0 || errno == EEXIST);
}

static const char *get_app_support_dir(void) {
    static char dir[1024] = "";
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    (void)once;
    if (dir[0]) return dir;
#ifdef M1DDC_GUI_TEST
    const char *env = getenv("M1DDC_GUI_TEST_DIR");
    if (env && *env) {
        copy_str(dir, sizeof(dir), env);
        mkdir_p(dir);
        return dir;
    }
#endif
    const char *home = getenv("HOME");
    if (!home || !*home) home = "/tmp";
    snprintf(dir, sizeof(dir), "%s/Library/Application Support/m1ddc-wrapper", home);
    mkdir_p(dir);
    return dir;
}

#if !defined(NDEBUG) || defined(M1DDC_GUI_VERBOSE_LOG)
static pthread_mutex_t g_logMutex = PTHREAD_MUTEX_INITIALIZER;
static void app_log(const char *fmt, ...) {
    pthread_mutex_lock(&g_logMutex);
    char logPath[1024];
    snprintf(logPath, sizeof(logPath), "%s/daemon.log", get_app_support_dir());
    struct stat st;
    const char *mode = "a";
    if (stat(logPath, &st) == 0 && st.st_size > 256 * 1024) mode = "w";
    FILE *f = fopen(logPath, mode);
    if (f) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        struct tm tmv;
        localtime_r(&ts.tv_sec, &tmv);
        fprintf(f, "[%02d:%02d:%02d.%03d] ",
                tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)(ts.tv_nsec / 1000000L));
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fputc('\n', f);
        fclose(f);
    }
    pthread_mutex_unlock(&g_logMutex);
}
#else
static void app_log(const char *fmt, ...) {
    (void)fmt;
}
#endif

/* ============================================================================
 * SECTION 3: Self-Contained JSON DOM Parser & Pretty Serializer
 * ============================================================================ */

typedef enum {
    JSON_NULL = 0,
    JSON_BOOL,
    JSON_NUMBER,
    JSON_STRING,
    JSON_ARRAY,
    JSON_OBJECT
} JsonType;

typedef struct JsonValue JsonValue;
typedef struct {
    char *key;
    JsonValue *value;
} JsonMember;

struct JsonValue {
    JsonType type;
    union {
        bool bool_val;
        double num_val;
        char *str_val;
        struct { JsonValue **items; size_t count; size_t cap; } arr;
        struct { JsonMember *members; size_t count; size_t cap; } obj;
    } u;
};

static JsonValue *json_alloc(JsonType t) {
    JsonValue *v = (JsonValue *)calloc(1, sizeof(JsonValue));
    if (v) v->type = t;
    return v;
}

static JsonValue *json_new_bool(bool b) {
    JsonValue *v = json_alloc(JSON_BOOL);
    if (v) v->u.bool_val = b;
    return v;
}

static JsonValue *json_new_number(double n) {
    JsonValue *v = json_alloc(JSON_NUMBER);
    if (v) v->u.num_val = n;
    return v;
}

static JsonValue *json_new_string(const char *s) {
    JsonValue *v = json_alloc(JSON_STRING);
    if (!v) return NULL;
    v->u.str_val = strdup(s ? s : "");
    if (!v->u.str_val) { free(v); return NULL; }
    return v;
}

static JsonValue *json_new_array(void) { return json_alloc(JSON_ARRAY); }
static JsonValue *json_new_object(void) { return json_alloc(JSON_OBJECT); }

static void json_free(JsonValue *v) {
    if (!v) return;
    if (v->type == JSON_STRING) {
        free(v->u.str_val);
    } else if (v->type == JSON_ARRAY) {
        for (size_t i = 0; i < v->u.arr.count; i++) json_free(v->u.arr.items[i]);
        free(v->u.arr.items);
    } else if (v->type == JSON_OBJECT) {
        for (size_t i = 0; i < v->u.obj.count; i++) {
            free(v->u.obj.members[i].key);
            json_free(v->u.obj.members[i].value);
        }
        free(v->u.obj.members);
    }
    free(v);
}

static bool json_array_append(JsonValue *arr, JsonValue *val) {
    if (!arr || arr->type != JSON_ARRAY || !val) return false;
    if (arr->u.arr.count == arr->u.arr.cap) {
        size_t nc = arr->u.arr.cap ? arr->u.arr.cap * 2 : 8;
        JsonValue **ni = (JsonValue **)realloc(arr->u.arr.items, nc * sizeof(JsonValue *));
        if (!ni) return false;
        arr->u.arr.items = ni;
        arr->u.arr.cap = nc;
    }
    arr->u.arr.items[arr->u.arr.count++] = val;
    return true;
}

static JsonValue *json_object_get(const JsonValue *obj, const char *key) {
    if (!obj || obj->type != JSON_OBJECT || !key) return NULL;
    for (size_t i = 0; i < obj->u.obj.count; i++) {
        if (strcmp(obj->u.obj.members[i].key, key) == 0) return obj->u.obj.members[i].value;
    }
    return NULL;
}

static bool json_object_set(JsonValue *obj, const char *key, JsonValue *val) {
    if (!obj || obj->type != JSON_OBJECT || !key || !val) return false;
    for (size_t i = 0; i < obj->u.obj.count; i++) {
        if (strcmp(obj->u.obj.members[i].key, key) == 0) {
            json_free(obj->u.obj.members[i].value);
            obj->u.obj.members[i].value = val;
            return true;
        }
    }
    if (obj->u.obj.count == obj->u.obj.cap) {
        size_t nc = obj->u.obj.cap ? obj->u.obj.cap * 2 : 8;
        JsonMember *nm = (JsonMember *)realloc(obj->u.obj.members, nc * sizeof(JsonMember));
        if (!nm) return false;
        obj->u.obj.members = nm;
        obj->u.obj.cap = nc;
    }
    char *kdup = strdup(key);
    if (!kdup) return false;
    obj->u.obj.members[obj->u.obj.count].key = kdup;
    obj->u.obj.members[obj->u.obj.count].value = val;
    obj->u.obj.count++;
    return true;
}

static bool json_get_bool(const JsonValue *obj, const char *key, bool def) {
    JsonValue *v = json_object_get(obj, key);
    if (!v) return def;
    if (v->type == JSON_BOOL) return v->u.bool_val;
    if (v->type == JSON_NUMBER) return v->u.num_val != 0.0;
    return def;
}

static int json_get_int(const JsonValue *obj, const char *key, int def) {
    JsonValue *v = json_object_get(obj, key);
    if (!v) return def;
    if (v->type == JSON_NUMBER) return (int)v->u.num_val;
    if (v->type == JSON_STRING && v->u.str_val) return atoi(v->u.str_val);
    return def;
}

static const char *json_get_str(const JsonValue *obj, const char *key, const char *def) {
    JsonValue *v = json_object_get(obj, key);
    if (v && v->type == JSON_STRING && v->u.str_val) return v->u.str_val;
    return def;
}

typedef struct { const char *p; int depth; } JsonParser;

static void jp_ws(JsonParser *jp) {
    while (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\r' || *jp->p == '\n') jp->p++;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_hex4(const char *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hex_val(p[i]);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    *out = v;
    return true;
}

static char *jp_parse_raw_string(JsonParser *jp) {
    if (*jp->p != '"') return NULL;
    jp->p++;
    size_t cap = 64, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;

    while (*jp->p && *jp->p != '"') {
        unsigned char c = (unsigned char)*jp->p++;
        if (c < 0x20) { free(buf); return NULL; }
        if (c == '\\') {
            char esc = *jp->p++;
            if (!esc) { free(buf); return NULL; }
            if (esc == '"' || esc == '\\' || esc == '/') c = (unsigned char)esc;
            else if (esc == 'b') c = '\b';
            else if (esc == 'f') c = '\f';
            else if (esc == 'n') c = '\n';
            else if (esc == 'r') c = '\r';
            else if (esc == 't') c = '\t';
            else if (esc == 'u') {
                uint32_t cp = 0;
                if (!parse_hex4(jp->p, &cp)) { free(buf); return NULL; }
                jp->p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && jp->p[0] == '\\' && jp->p[1] == 'u') {
                    uint32_t low = 0;
                    if (parse_hex4(jp->p + 2, &low) && low >= 0xDC00 && low <= 0xDFFF) {
                        jp->p += 6;
                        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                    }
                }
                if (len + 5 >= cap) {
                    cap *= 2;
                    char *nb = (char *)realloc(buf, cap);
                    if (!nb) { free(buf); return NULL; }
                    buf = nb;
                }
                if (cp < 0x80) {
                    buf[len++] = (char)cp;
                } else if (cp < 0x800) {
                    buf[len++] = (char)(0xC0 | (cp >> 6));
                    buf[len++] = (char)(0x80 | (cp & 0x3F));
                } else if (cp < 0x10000) {
                    buf[len++] = (char)(0xE0 | (cp >> 12));
                    buf[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    buf[len++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    buf[len++] = (char)(0xF0 | (cp >> 18));
                    buf[len++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    buf[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    buf[len++] = (char)(0x80 | (cp & 0x3F));
                }
                continue;
            } else {
                free(buf);
                return NULL;
            }
        }
        if (len + 2 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        buf[len++] = (char)c;
    }
    if (*jp->p != '"') { free(buf); return NULL; }
    jp->p++;
    buf[len] = '\0';
    return buf;
}

static JsonValue *jp_parse_value(JsonParser *jp);

static JsonValue *jp_parse_array(JsonParser *jp) {
    if (*jp->p != '[' || jp->depth >= 64) return NULL;
    jp->p++;
    jp->depth++;
    JsonValue *arr = json_new_array();
    if (!arr) return NULL;
    jp_ws(jp);
    if (*jp->p == ']') { jp->p++; jp->depth--; return arr; }
    while (1) {
        jp_ws(jp);
        JsonValue *item = jp_parse_value(jp);
        if (!item || !json_array_append(arr, item)) {
            json_free(item);
            json_free(arr);
            return NULL;
        }
        jp_ws(jp);
        if (*jp->p == ',') { jp->p++; continue; }
        if (*jp->p == ']') { jp->p++; jp->depth--; return arr; }
        json_free(arr);
        return NULL;
    }
}

static JsonValue *jp_parse_object(JsonParser *jp) {
    if (*jp->p != '{' || jp->depth >= 64) return NULL;
    jp->p++;
    jp->depth++;
    JsonValue *obj = json_new_object();
    if (!obj) return NULL;
    jp_ws(jp);
    if (*jp->p == '}') { jp->p++; jp->depth--; return obj; }
    while (1) {
        jp_ws(jp);
        char *key = jp_parse_raw_string(jp);
        if (!key) { json_free(obj); return NULL; }
        jp_ws(jp);
        if (*jp->p != ':') { free(key); json_free(obj); return NULL; }
        jp->p++;
        jp_ws(jp);
        JsonValue *val = jp_parse_value(jp);
        if (!val || !json_object_set(obj, key, val)) {
            free(key);
            json_free(val);
            json_free(obj);
            return NULL;
        }
        free(key);
        jp_ws(jp);
        if (*jp->p == ',') { jp->p++; continue; }
        if (*jp->p == '}') { jp->p++; jp->depth--; return obj; }
        json_free(obj);
        return NULL;
    }
}

static JsonValue *jp_parse_value(JsonParser *jp) {
    jp_ws(jp);
    char c = *jp->p;
    if (c == '"') {
        char *s = jp_parse_raw_string(jp);
        if (!s) return NULL;
        JsonValue *v = json_alloc(JSON_STRING);
        if (!v) { free(s); return NULL; }
        v->u.str_val = s;
        return v;
    }
    if (c == '{') return jp_parse_object(jp);
    if (c == '[') return jp_parse_array(jp);
    if (strncmp(jp->p, "true", 4) == 0) { jp->p += 4; return json_new_bool(true); }
    if (strncmp(jp->p, "false", 5) == 0) { jp->p += 5; return json_new_bool(false); }
    if (strncmp(jp->p, "null", 4) == 0) { jp->p += 4; return json_alloc(JSON_NULL); }
    if (c == '-' || isdigit((unsigned char)c)) {
        char *end = NULL;
        double d = strtod(jp->p, &end);
        if (end == jp->p || !isfinite(d)) return NULL;
        jp->p = end;
        return json_new_number(d);
    }
    return NULL;
}

static JsonValue *json_parse(const char *text) {
    if (!text) return NULL;
    if ((unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) {
        text += 3; /* Skip UTF-8 BOM if present */
    }
    JsonParser jp = { text, 0 };
    JsonValue *root = jp_parse_value(&jp);
    if (!root) return NULL;
    jp_ws(&jp);
    if (*jp.p != '\0') { json_free(root); return NULL; }
    return root;
}

typedef struct { char *buf; size_t len; size_t cap; } StrBuf;

static bool sb_append_n(StrBuf *sb, const char *s, size_t n) {
    if (sb->len + n + 1 > sb->cap) {
        size_t nc = sb->cap ? sb->cap * 2 : 512;
        while (nc < sb->len + n + 1) nc *= 2;
        char *nb = (char *)realloc(sb->buf, nc);
        if (!nb) return false;
        sb->buf = nb;
        sb->cap = nc;
    }
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
    return true;
}

static bool sb_append(StrBuf *sb, const char *s) { return sb_append_n(sb, s, strlen(s)); }

static bool sb_append_json_str(StrBuf *sb, const char *s) {
    if (!sb_append_n(sb, "\"", 1)) return false;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        char esc[8];
        if (*p == '"')       { if (!sb_append(sb, "\\\"")) return false; }
        else if (*p == '\\') { if (!sb_append(sb, "\\\\")) return false; }
        else if (*p == '\b') { if (!sb_append(sb, "\\b"))  return false; }
        else if (*p == '\f') { if (!sb_append(sb, "\\f"))  return false; }
        else if (*p == '\n') { if (!sb_append(sb, "\\n"))  return false; }
        else if (*p == '\r') { if (!sb_append(sb, "\\r"))  return false; }
        else if (*p == '\t') { if (!sb_append(sb, "\\t"))  return false; }
        else if (*p < 0x20) {
            snprintf(esc, sizeof(esc), "\\u%04x", *p);
            if (!sb_append(sb, esc)) return false;
        } else {
            if (!sb_append_n(sb, (const char *)p, 1)) return false;
        }
    }
    return sb_append_n(sb, "\"", 1);
}

static bool sb_indent(StrBuf *sb, int depth) {
    for (int i = 0; i < depth; i++) {
        if (!sb_append_n(sb, "  ", 2)) return false;
    }
    return true;
}

static bool json_ser_val(StrBuf *sb, const JsonValue *v, int depth) {
    if (!v || v->type == JSON_NULL) return sb_append(sb, "null");
    if (v->type == JSON_BOOL) return sb_append(sb, v->u.bool_val ? "true" : "false");
    if (v->type == JSON_NUMBER) {
        char nb[64];
        double d = v->u.num_val;
        if (!isfinite(d)) d = 0.0;
        if (fabs(d - round(d)) < 1e-9 && fabs(d) < 9e15) {
            snprintf(nb, sizeof(nb), "%lld", (long long)llround(d));
        } else {
            snprintf(nb, sizeof(nb), "%.15g", d);
        }
        return sb_append(sb, nb);
    }
    if (v->type == JSON_STRING) return sb_append_json_str(sb, v->u.str_val);
    if (v->type == JSON_ARRAY) {
        if (v->u.arr.count == 0) return sb_append(sb, "[]");
        if (!sb_append(sb, "[\n")) return false;
        for (size_t i = 0; i < v->u.arr.count; i++) {
            if (!sb_indent(sb, depth + 1)) return false;
            if (!json_ser_val(sb, v->u.arr.items[i], depth + 1)) return false;
            if (!sb_append(sb, (i + 1 < v->u.arr.count) ? ",\n" : "\n")) return false;
        }
        if (!sb_indent(sb, depth)) return false;
        return sb_append(sb, "]");
    }
    if (v->type == JSON_OBJECT) {
        if (v->u.obj.count == 0) return sb_append(sb, "{}");
        if (!sb_append(sb, "{\n")) return false;
        for (size_t i = 0; i < v->u.obj.count; i++) {
            if (!sb_indent(sb, depth + 1)) return false;
            if (!sb_append_json_str(sb, v->u.obj.members[i].key)) return false;
            if (!sb_append(sb, ": ")) return false;
            if (!json_ser_val(sb, v->u.obj.members[i].value, depth + 1)) return false;
            if (!sb_append(sb, (i + 1 < v->u.obj.count) ? ",\n" : "\n")) return false;
        }
        if (!sb_indent(sb, depth)) return false;
        return sb_append(sb, "}");
    }
    return false;
}

static char *json_serialize(const JsonValue *v) {
    StrBuf sb = { NULL, 0, 0 };
    if (!json_ser_val(&sb, v, 0)) { free(sb.buf); return NULL; }
    sb_append_n(&sb, "\n", 1);
    return sb.buf;
}

/* ============================================================================
 * SECTION 4: Settings Persistence, Atomic Save, Import/Export & LaunchAgent
 * ============================================================================ */

static pthread_mutex_t g_settingsMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_settingsFileMutex = PTHREAD_MUTEX_INITIALIZER;

static void settings_lock(void) { pthread_mutex_lock(&g_settingsMutex); }
static void settings_unlock(void) { pthread_mutex_unlock(&g_settingsMutex); }

static void settings_get_default(AppSettings *s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->ddc_read_wait_ms = DDC_READ_WAIT / 1000;
    s->start_on_login = false;
    s->enable_system_color_filters = false;
    s->show_default_brightness_sliders = true;
    s->left_click_action = 0;  /* Open Popout Menu */
    s->left_click_gamma = 0;   /* Last Used */
    s->right_click_action = 1; /* None */
    s->right_click_gamma = 0;  /* Last Used */
    s->last_gamma_filter = GAMMA_FILTER_DARKROOM;
}

static bool settings_get_path(char *out, size_t cap) {
    if (!out || cap == 0) return false;
    snprintf(out, cap, "%s/settings.json", get_app_support_dir());
    return true;
}

static bool has_any_known_settings_key(const JsonValue *root) {
    static const char *const keys[] = {
        "UsePointsForBrightness", "DdcReadWaitMs", "StartOnLogin",
        "EnableSystemColorFilters", "ShowDefaultBrightnessSliders",
        "LeftClickAction", "LeftClickGamma", "LeftClickPresetId",
        "RightClickAction", "RightClickGamma", "RightClickPresetId",
        "LastGammaFilter", "BrightnessShortcuts", "KnownMonitors",
        "AppPresets", "DdcSchedules", "MenuSliders", "CustomGammaFilters",
        "PresetTriggers"
    };
    if (!root || root->type != JSON_OBJECT) return false;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (json_object_get(root, keys[i]) != NULL) return true;
    }
    return false;
}

static int clamp_opt_pct(int v) {
    if (v < 0) return -1;
    if (v > 100) return 100;
    return v;
}

static bool gamma_mode_is_valid(int mode, const AppSettings *s) {
    if (mode >= GAMMA_FILTER_NONE && mode < GAMMA_FILTER_COUNT) return true;
    int idx = mode - GAMMA_FILTER_CUSTOM_BASE;
    return (s && idx >= 0 && idx < s->custom_gamma_count);
}

static bool settings_parse_json(const JsonValue *root, AppSettings *s, bool require_known_key) {
    if (!root || root->type != JSON_OBJECT || !s) return false;
    if (require_known_key && !has_any_known_settings_key(root)) return false;

    settings_get_default(s);
    int rw = json_get_int(root, "DdcReadWaitMs", DDC_READ_WAIT / 1000);
    if (rw < 1) rw = 1;
    if (rw > DDC_READ_WAIT_MAX_MS) rw = DDC_READ_WAIT_MAX_MS;
    s->ddc_read_wait_ms = rw;
    s->start_on_login = json_get_bool(root, "StartOnLogin", false);
    s->enable_system_color_filters = json_get_bool(root, "EnableSystemColorFilters", false);
    s->show_default_brightness_sliders = json_get_bool(root, "ShowDefaultBrightnessSliders", true);
    int lca = json_get_int(root, "LeftClickAction", 0);
    if (lca < 0 || lca > 4) lca = 0;
    s->left_click_action = lca;
    s->left_click_gamma = json_get_int(root, "LeftClickGamma", 0);
    copy_str(s->left_click_preset_id, sizeof(s->left_click_preset_id), json_get_str(root, "LeftClickPresetId", ""));
    int rca = json_get_int(root, "RightClickAction", 1);
    if (rca < 0 || rca > 4) rca = 1;
    s->right_click_action = rca;
    s->right_click_gamma = json_get_int(root, "RightClickGamma", 0);
    copy_str(s->right_click_preset_id, sizeof(s->right_click_preset_id), json_get_str(root, "RightClickPresetId", ""));
    s->last_gamma_filter = json_get_int(root, "LastGammaFilter", GAMMA_FILTER_DARKROOM);

    JsonValue *sc = json_object_get(root, "BrightnessShortcuts");
    if (sc && sc->type == JSON_ARRAY) {
        for (size_t i = 0; i < sc->u.arr.count && s->shortcut_count < MAX_SHORTCUT_RULES; i++) {
            JsonValue *it = sc->u.arr.items[i];
            if (!it || it->type != JSON_OBJECT) continue;
            BrightnessShortcutRule *r = &s->shortcuts[s->shortcut_count];
            memset(r, 0, sizeof(*r));

            const char *id = json_get_str(it, "Id", "");
            if (*id) copy_str(r->id, sizeof(r->id), id);
            else generate_rule_id(r->id, sizeof(r->id));
            for (int k = 0; k < s->shortcut_count; k++) {
                if (strcmp(s->shortcuts[k].id, r->id) == 0) {
                    generate_rule_id(r->id, sizeof(r->id));
                    break;
                }
            }

            copy_str(r->accelerator, sizeof(r->accelerator), json_get_str(it, "Accelerator", ""));
            const char *tgt = json_get_str(it, "TargetMonitorId", "ALL");
            copy_str(r->target_monitor_id, sizeof(r->target_monitor_id), *tgt ? tgt : "ALL");

            JsonValue *vf = json_object_get(it, "Feature");
            r->feature = DDC_FEATURE_BRIGHTNESS;
            if (vf && vf->type == JSON_STRING) {
                const char *fs = vf->u.str_val;
                if (strcasecmp(fs, "Contrast") == 0 || strcmp(fs, "1") == 0) r->feature = DDC_FEATURE_CONTRAST;
                else if (strcasecmp(fs, "Volume") == 0 || strcasecmp(fs, "SpeakerVolume") == 0 || strcmp(fs, "2") == 0) r->feature = DDC_FEATURE_VOLUME;
                else if (strcasecmp(fs, "PowerMode") == 0 || strcasecmp(fs, "Power") == 0 || strcmp(fs, "3") == 0) r->feature = DDC_FEATURE_POWER_MODE;
                else if (strcasecmp(fs, "Mute") == 0 || strcmp(fs, "4") == 0) r->feature = DDC_FEATURE_MUTE;
                else if (strcasecmp(fs, "Input") == 0 || strcasecmp(fs, "InputSource") == 0 || strcmp(fs, "5") == 0) r->feature = DDC_FEATURE_INPUT;
                else if (strcasecmp(fs, "Red") == 0 || strcasecmp(fs, "RedGain") == 0 || strcmp(fs, "6") == 0) r->feature = DDC_FEATURE_RED;
                else if (strcasecmp(fs, "Green") == 0 || strcasecmp(fs, "GreenGain") == 0 || strcmp(fs, "7") == 0) r->feature = DDC_FEATURE_GREEN;
                else if (strcasecmp(fs, "Blue") == 0 || strcasecmp(fs, "BlueGain") == 0 || strcmp(fs, "8") == 0) r->feature = DDC_FEATURE_BLUE;
            } else if (vf && vf->type == JSON_NUMBER) {
                int fv = (int)vf->u.num_val;
                if (fv >= 0 && fv <= 8) r->feature = (DdcFeatureType)fv;
            }

            JsonValue *va = json_object_get(it, "Action");
            r->action = SHORTCUT_INCREASE;
            if (va && va->type == JSON_STRING) {
                if (strcasecmp(va->u.str_val, "Decrease") == 0 || strcmp(va->u.str_val, "1") == 0) r->action = SHORTCUT_DECREASE;
                else if (strcasecmp(va->u.str_val, "SetTo") == 0 || strcmp(va->u.str_val, "2") == 0) r->action = SHORTCUT_SET_TO;
                else if (strcasecmp(va->u.str_val, "Toggle") == 0 || strcmp(va->u.str_val, "3") == 0) r->action = SHORTCUT_TOGGLE;
            } else if (va && va->type == JSON_NUMBER) {
                int av = (int)va->u.num_val;
                if (av >= 0 && av <= 3) r->action = (ShortcutAction)av;
            }

            int val = json_get_int(it, "Value", 10);
            if (r->feature == DDC_FEATURE_POWER_MODE) {
                if (r->action != SHORTCUT_SET_TO && r->action != SHORTCUT_TOGGLE) r->action = SHORTCUT_SET_TO;
                if (val < 1 || val > 5) val = 4;
            } else if (r->feature == DDC_FEATURE_MUTE) {
                if (r->action != SHORTCUT_SET_TO && r->action != SHORTCUT_TOGGLE) r->action = SHORTCUT_TOGGLE;
                if (val != 1 && val != 2) val = 1;
            } else if (r->feature == DDC_FEATURE_INPUT) {
                r->action = SHORTCUT_SET_TO;
                if (val < 0) val = 15;
                if (val > 65535) val = 65535;
            } else {
                if (r->action == SHORTCUT_TOGGLE) r->action = SHORTCUT_SET_TO;
                if (r->action == SHORTCUT_SET_TO) {
                    if (val < 0) val = 0;
                } else {
                    if (val < 1) val = 1;
                }
                if (val > 100) val = 100;
            }
            r->value = val;

            const char *unit = json_get_str(it, "Unit", "%");
            copy_str(r->unit, sizeof(r->unit), strcmp(unit, "pts") == 0 ? "pts" : "%");
            r->enabled = json_get_bool(it, "Enabled", true);
            s->shortcut_count++;
        }
    }

    JsonValue *km = json_object_get(root, "KnownMonitors");
    if (km && km->type == JSON_ARRAY) {
        for (size_t i = 0; i < km->u.arr.count && s->known_monitor_count < MAX_KNOWN_MONITORS; i++) {
            JsonValue *it = km->u.arr.items[i];
            if (!it || it->type != JSON_OBJECT) continue;
            const char *hw = json_get_str(it, "HardwareId", "");
            if (!hw || !*hw) continue;

            bool dup = false;
            for (int k = 0; k < s->known_monitor_count; k++) {
                if (strcasecmp(s->known_monitors[k].hardware_id, hw) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;

            KnownMonitorEntry *m = &s->known_monitors[s->known_monitor_count++];
            memset(m, 0, sizeof(*m));
            copy_str(m->hardware_id, sizeof(m->hardware_id), hw);
            copy_str(m->legacy_id, sizeof(m->legacy_id), json_get_str(it, "LegacyHardwareId", ""));
            copy_str(m->cg_uuid, sizeof(m->cg_uuid), json_get_str(it, "CgUuid", ""));
            copy_str(m->edid_uuid, sizeof(m->edid_uuid), json_get_str(it, "EdidUuid", ""));
            copy_str(m->alph_num_serial, sizeof(m->alph_num_serial), json_get_str(it, "AlphNumSerial", ""));
            m->vendor = (uint32_t)json_get_int(it, "Vendor", 0);
            m->model = (uint32_t)json_get_int(it, "Model", 0);
            m->serial = (uint32_t)json_get_int(it, "Serial", 0);
            copy_str(m->device_name, sizeof(m->device_name), json_get_str(it, "DeviceName", ""));
            copy_str(m->system_model_name, sizeof(m->system_model_name), json_get_str(it, "SystemModelName", "Display"));
            m->is_internal = json_get_bool(it, "IsInternal", false);
            if (m->is_internal) {
                m->nickname[0] = '\0';
            } else {
                copy_str(m->nickname, sizeof(m->nickname), json_get_str(it, "Nickname", ""));
            }
            int lb = json_get_int(it, "LastBrightness", 50);
            if (lb < 0) lb = 0;
            if (lb > 100) lb = 100;
            m->last_brightness = lb;
            int es = json_get_int(it, "EnabledSliders", (int)SLIDER_BRIGHTNESS);
            if (es < 0) es = (int)SLIDER_BRIGHTNESS;
            m->enabled_sliders = (uint32_t)(es & 0x7F);
            int gf = json_get_int(it, "GammaFilter", GAMMA_FILTER_NONE);
            if (gf < 0 || (gf >= GAMMA_FILTER_COUNT && gf < GAMMA_FILTER_CUSTOM_BASE)) gf = GAMMA_FILTER_NONE;
            m->gamma_filter = gf;
            int gd = json_get_int(it, "GammaDimPct", 100);
            if (gd < 10) gd = 10;
            if (gd > 100) gd = 100;
            m->gamma_dim_pct = gd;
            copy_str(m->first_seen, sizeof(m->first_seen), json_get_str(it, "FirstSeen", ""));
            copy_str(m->last_seen, sizeof(m->last_seen), json_get_str(it, "LastSeen", ""));
            const char *disp = json_get_str(it, "DisplayName", "");
            if (m->is_internal) copy_str(m->display_name, sizeof(m->display_name), m->system_model_name);
            else if (m->nickname[0]) copy_str(m->display_name, sizeof(m->display_name), m->nickname);
            else if (*disp) copy_str(m->display_name, sizeof(m->display_name), disp);
            else copy_str(m->display_name, sizeof(m->display_name), m->system_model_name);
        }
    }

    JsonValue *ap = json_object_get(root, "AppPresets");
    if (ap && ap->type == JSON_ARRAY) {
        for (size_t i = 0; i < ap->u.arr.count && s->app_preset_count < MAX_APP_PRESETS; i++) {
            JsonValue *it = ap->u.arr.items[i];
            if (!it || it->type != JSON_OBJECT) continue;
            AppPresetRule *p = &s->app_presets[s->app_preset_count++];
            memset(p, 0, sizeof(*p));
            const char *id = json_get_str(it, "Id", "");
            if (*id) copy_str(p->id, sizeof(p->id), id);
            else generate_rule_id(p->id, sizeof(p->id));
            copy_str(p->bundle_id, sizeof(p->bundle_id), json_get_str(it, "BundleId", ""));
            copy_str(p->app_name, sizeof(p->app_name), json_get_str(it, "AppName", ""));
            const char *tgt = json_get_str(it, "TargetMonitorId", "ALL");
            copy_str(p->target_monitor_id, sizeof(p->target_monitor_id), *tgt ? tgt : "ALL");
            p->brightness = clamp_opt_pct(json_get_int(it, "Brightness", -1));
            p->contrast   = clamp_opt_pct(json_get_int(it, "Contrast", -1));
            p->volume     = clamp_opt_pct(json_get_int(it, "Volume", -1));
            p->red        = clamp_opt_pct(json_get_int(it, "Red", -1));
            p->green      = clamp_opt_pct(json_get_int(it, "Green", -1));
            p->blue       = clamp_opt_pct(json_get_int(it, "Blue", -1));
            int gf = json_get_int(it, "GammaFilter", -1);
            if (gf < -1 || (gf >= GAMMA_FILTER_COUNT && gf < GAMMA_FILTER_CUSTOM_BASE)) gf = -1;
            p->gamma_filter = gf;
            p->disable_night_shift = json_get_bool(it, "DisableNightShift", false);
            p->enabled = json_get_bool(it, "Enabled", true);
        }
    }

    JsonValue *ds = json_object_get(root, "DdcSchedules");
    if (ds && ds->type == JSON_ARRAY) {
        for (size_t i = 0; i < ds->u.arr.count && s->schedule_count < MAX_SCHEDULE_RULES; i++) {
            JsonValue *it = ds->u.arr.items[i];
            if (!it || it->type != JSON_OBJECT) continue;
            DdcScheduleRule *sc = &s->schedules[s->schedule_count++];
            memset(sc, 0, sizeof(*sc));
            const char *id = json_get_str(it, "Id", "");
            if (*id) copy_str(sc->id, sizeof(sc->id), id);
            else generate_rule_id(sc->id, sizeof(sc->id));
            int hr = json_get_int(it, "Hour", 20);
            if (hr < 0) hr = 0;
            if (hr > 23) hr = 23;
            int mn = json_get_int(it, "Minute", 0);
            if (mn < 0) mn = 0;
            if (mn > 59) mn = 59;
            sc->hour = hr;
            sc->minute = mn;
            int dm = json_get_int(it, "DaysMask", 0x7F);
            sc->days_mask = (uint8_t)(dm & 0x7F);
            if (sc->days_mask == 0) sc->days_mask = 0x7F;
            const char *tgt = json_get_str(it, "TargetMonitorId", "ALL");
            copy_str(sc->target_monitor_id, sizeof(sc->target_monitor_id), *tgt ? tgt : "ALL");
            sc->brightness = clamp_opt_pct(json_get_int(it, "Brightness", -1));
            sc->contrast   = clamp_opt_pct(json_get_int(it, "Contrast", -1));
            int gf = json_get_int(it, "GammaFilter", -1);
            if (gf < -1 || (gf >= GAMMA_FILTER_COUNT && gf < GAMMA_FILTER_CUSTOM_BASE)) gf = -1;
            sc->gamma_filter = gf;
            copy_str(sc->preset_id, sizeof(sc->preset_id), json_get_str(it, "PresetId", ""));
            sc->enabled = json_get_bool(it, "Enabled", true);
        }
    }

    JsonValue *ms = json_object_get(root, "MenuSliders");
    if (ms && ms->type == JSON_ARRAY) {
        for (size_t i = 0; i < ms->u.arr.count && s->menu_slider_count < MAX_MENU_SLIDER_RULES; i++) {
            JsonValue *it = ms->u.arr.items[i];
            if (!it || it->type != JSON_OBJECT) continue;
            MenuSliderRule *mr = &s->menu_sliders[s->menu_slider_count++];
            memset(mr, 0, sizeof(*mr));
            const char *id = json_get_str(it, "Id", "");
            if (*id) copy_str(mr->id, sizeof(mr->id), id);
            else generate_rule_id(mr->id, sizeof(mr->id));
            const char *tgt = json_get_str(it, "TargetMonitorId", "ALL");
            copy_str(mr->target_monitor_id, sizeof(mr->target_monitor_id), *tgt ? tgt : "ALL");
            mr->feature = json_get_int(it, "Feature", DDC_FEATURE_BRIGHTNESS);
        }
    }

    JsonValue *cg = json_object_get(root, "CustomGammaFilters");
    if (cg && cg->type == JSON_ARRAY) {
        for (size_t i = 0; i < cg->u.arr.count && s->custom_gamma_count < MAX_CUSTOM_GAMMA_FILTERS; i++) {
            JsonValue *it = cg->u.arr.items[i];
            if (!it || it->type != JSON_OBJECT) continue;
            CustomGammaFilter *f = &s->custom_gammas[s->custom_gamma_count++];
            memset(f, 0, sizeof(*f));
            const char *id = json_get_str(it, "Id", "");
            if (*id) copy_str(f->id, sizeof(f->id), id);
            else generate_rule_id(f->id, sizeof(f->id));
            copy_str(f->name, sizeof(f->name), json_get_str(it, "Name", "Custom Filter"));
            int rp = json_get_int(it, "RedPct", 100); if (rp < 0) rp = 0; if (rp > 100) rp = 100;
            int gp = json_get_int(it, "GreenPct", 100); if (gp < 0) gp = 0; if (gp > 100) gp = 100;
            int bp = json_get_int(it, "BluePct", 100); if (bp < 0) bp = 0; if (bp > 100) bp = 100;
            int gx = json_get_int(it, "GammaX100", 100); if (gx < 50) gx = 50; if (gx > 300) gx = 300;
            f->red_pct = rp; f->green_pct = gp; f->blue_pct = bp; f->gamma_x100 = gx;
            f->invert = json_get_bool(it, "Invert", false);
        }
    }

    /* Validate custom gamma references */
    if (s->left_click_gamma != 0 && !gamma_mode_is_valid(s->left_click_gamma, s)) s->left_click_gamma = 0;
    if (s->right_click_gamma != 0 && !gamma_mode_is_valid(s->right_click_gamma, s)) s->right_click_gamma = 0;
    if (s->last_gamma_filter == GAMMA_FILTER_NONE || !gamma_mode_is_valid(s->last_gamma_filter, s)) {
        s->last_gamma_filter = GAMMA_FILTER_DARKROOM;
    }

    JsonValue *tr = json_object_get(root, "PresetTriggers");
    if (tr && tr->type == JSON_ARRAY) {
        for (size_t i = 0; i < tr->u.arr.count && s->trigger_count < MAX_PRESET_TRIGGERS; i++) {
            JsonValue *it = tr->u.arr.items[i];
            if (!it || it->type != JSON_OBJECT) continue;
            PresetTrigger *t = &s->triggers[s->trigger_count++];
            memset(t, 0, sizeof(*t));
            const char *id = json_get_str(it, "Id", "");
            if (*id) copy_str(t->id, sizeof(t->id), id);
            else generate_rule_id(t->id, sizeof(t->id));
            copy_str(t->preset_id, sizeof(t->preset_id), json_get_str(it, "PresetId", ""));
            int ty = json_get_int(it, "Type", 0);
            t->type = (ty == 1) ? 1 : 0;
            copy_str(t->bundle_id, sizeof(t->bundle_id), json_get_str(it, "BundleId", ""));
            copy_str(t->app_name, sizeof(t->app_name), json_get_str(it, "AppName", ""));
            int hr = json_get_int(it, "Hour", 21); if (hr < 0) hr = 0; if (hr > 23) hr = 23;
            int mn = json_get_int(it, "Minute", 0); if (mn < 0) mn = 0; if (mn > 59) mn = 59;
            t->hour = hr; t->minute = mn;
            int dm = json_get_int(it, "DaysMask", 0x7F);
            t->days_mask = (uint8_t)((dm & 0x7F) ? (dm & 0x7F) : 0x7F);
            t->enabled = json_get_bool(it, "Enabled", true);
        }
    }
    return true;
}

static JsonValue *settings_build_json(const AppSettings *s) {
    JsonValue *root = json_new_object();
    if (!root) return NULL;

    json_object_set(root, "DdcReadWaitMs", json_new_number((double)s->ddc_read_wait_ms));
    json_object_set(root, "StartOnLogin", json_new_bool(s->start_on_login));
    json_object_set(root, "EnableSystemColorFilters", json_new_bool(s->enable_system_color_filters));
    json_object_set(root, "ShowDefaultBrightnessSliders", json_new_bool(s->show_default_brightness_sliders));
    json_object_set(root, "LeftClickAction", json_new_number((double)s->left_click_action));
    json_object_set(root, "LeftClickGamma", json_new_number((double)s->left_click_gamma));
    json_object_set(root, "LeftClickPresetId", json_new_string(s->left_click_preset_id));
    json_object_set(root, "RightClickAction", json_new_number((double)s->right_click_action));
    json_object_set(root, "RightClickGamma", json_new_number((double)s->right_click_gamma));
    json_object_set(root, "RightClickPresetId", json_new_string(s->right_click_preset_id));
    json_object_set(root, "LastGammaFilter", json_new_number((double)s->last_gamma_filter));

    JsonValue *arr_sc = json_new_array();
    if (arr_sc) {
        for (int i = 0; i < s->shortcut_count && i < MAX_SHORTCUT_RULES; i++) {
            const BrightnessShortcutRule *r = &s->shortcuts[i];
            JsonValue *o = json_new_object();
            if (!o) continue;
            json_object_set(o, "Id", json_new_string(r->id));
            json_object_set(o, "Accelerator", json_new_string(r->accelerator));
            json_object_set(o, "TargetMonitorId", json_new_string(r->target_monitor_id));

            const char *feat_s = "Brightness";
            switch (r->feature) {
                case DDC_FEATURE_CONTRAST:   feat_s = "Contrast"; break;
                case DDC_FEATURE_VOLUME:     feat_s = "Volume"; break;
                case DDC_FEATURE_POWER_MODE: feat_s = "PowerMode"; break;
                case DDC_FEATURE_MUTE:       feat_s = "Mute"; break;
                case DDC_FEATURE_INPUT:      feat_s = "Input"; break;
                case DDC_FEATURE_RED:        feat_s = "Red"; break;
                case DDC_FEATURE_GREEN:      feat_s = "Green"; break;
                case DDC_FEATURE_BLUE:       feat_s = "Blue"; break;
                default: break;
            }
            json_object_set(o, "Feature", json_new_string(feat_s));

            const char *act_s = "Increase";
            if (r->action == SHORTCUT_DECREASE) act_s = "Decrease";
            else if (r->action == SHORTCUT_SET_TO) act_s = "SetTo";
            else if (r->action == SHORTCUT_TOGGLE) act_s = "Toggle";
            json_object_set(o, "Action", json_new_string(act_s));
            json_object_set(o, "Value", json_new_number((double)r->value));
            json_object_set(o, "Unit", json_new_string(r->unit[0] ? r->unit : "%"));
            json_object_set(o, "Enabled", json_new_bool(r->enabled));
            json_array_append(arr_sc, o);
        }
        json_object_set(root, "BrightnessShortcuts", arr_sc);
    }

    JsonValue *arr_km = json_new_array();
    if (arr_km) {
        for (int i = 0; i < s->known_monitor_count && i < MAX_KNOWN_MONITORS; i++) {
            const KnownMonitorEntry *m = &s->known_monitors[i];
            if (!m->hardware_id[0]) continue;
            JsonValue *mo = json_new_object();
            if (!mo) continue;
            json_object_set(mo, "HardwareId", json_new_string(m->hardware_id));
            json_object_set(mo, "LegacyHardwareId", json_new_string(m->legacy_id));
            json_object_set(mo, "CgUuid", json_new_string(m->cg_uuid));
            json_object_set(mo, "EdidUuid", json_new_string(m->edid_uuid));
            json_object_set(mo, "AlphNumSerial", json_new_string(m->alph_num_serial));
            json_object_set(mo, "Vendor", json_new_number((double)m->vendor));
            json_object_set(mo, "Model", json_new_number((double)m->model));
            json_object_set(mo, "Serial", json_new_number((double)m->serial));
            json_object_set(mo, "DeviceName", json_new_string(m->device_name));
            json_object_set(mo, "SystemModelName", json_new_string(m->system_model_name));
            json_object_set(mo, "Nickname", json_new_string(m->nickname));
            json_object_set(mo, "DisplayName", json_new_string(m->nickname[0] ? m->nickname : m->system_model_name));
            json_object_set(mo, "IsInternal", json_new_bool(m->is_internal));
            json_object_set(mo, "LastBrightness", json_new_number((double)m->last_brightness));
            json_object_set(mo, "EnabledSliders", json_new_number((double)m->enabled_sliders));
            json_object_set(mo, "GammaFilter", json_new_number((double)m->gamma_filter));
            json_object_set(mo, "GammaDimPct", json_new_number((double)(m->gamma_dim_pct > 0 ? m->gamma_dim_pct : 100)));
            json_object_set(mo, "FirstSeen", json_new_string(m->first_seen));
            json_object_set(mo, "LastSeen", json_new_string(m->last_seen));
            json_array_append(arr_km, mo);
        }
        json_object_set(root, "KnownMonitors", arr_km);
    }

    JsonValue *arr_ap = json_new_array();
    if (arr_ap) {
        for (int i = 0; i < s->app_preset_count && i < MAX_APP_PRESETS; i++) {
            const AppPresetRule *p = &s->app_presets[i];
            JsonValue *po = json_new_object();
            if (!po) continue;
            json_object_set(po, "Id", json_new_string(p->id));
            json_object_set(po, "BundleId", json_new_string(p->bundle_id));
            json_object_set(po, "AppName", json_new_string(p->app_name));
            json_object_set(po, "TargetMonitorId", json_new_string(p->target_monitor_id));
            json_object_set(po, "Brightness", json_new_number((double)p->brightness));
            json_object_set(po, "Contrast", json_new_number((double)p->contrast));
            json_object_set(po, "Volume", json_new_number((double)p->volume));
            json_object_set(po, "Red", json_new_number((double)p->red));
            json_object_set(po, "Green", json_new_number((double)p->green));
            json_object_set(po, "Blue", json_new_number((double)p->blue));
            json_object_set(po, "GammaFilter", json_new_number((double)p->gamma_filter));
            json_object_set(po, "DisableNightShift", json_new_bool(p->disable_night_shift));
            json_object_set(po, "Enabled", json_new_bool(p->enabled));
            json_array_append(arr_ap, po);
        }
        json_object_set(root, "AppPresets", arr_ap);
    }

    JsonValue *arr_ds = json_new_array();
    if (arr_ds) {
        for (int i = 0; i < s->schedule_count && i < MAX_SCHEDULE_RULES; i++) {
            const DdcScheduleRule *sc = &s->schedules[i];
            JsonValue *so = json_new_object();
            if (!so) continue;
            json_object_set(so, "Id", json_new_string(sc->id));
            json_object_set(so, "Hour", json_new_number((double)sc->hour));
            json_object_set(so, "Minute", json_new_number((double)sc->minute));
            json_object_set(so, "DaysMask", json_new_number((double)sc->days_mask));
            json_object_set(so, "TargetMonitorId", json_new_string(sc->target_monitor_id));
            json_object_set(so, "Brightness", json_new_number((double)sc->brightness));
            json_object_set(so, "Contrast", json_new_number((double)sc->contrast));
            json_object_set(so, "GammaFilter", json_new_number((double)sc->gamma_filter));
            json_object_set(so, "PresetId", json_new_string(sc->preset_id));
            json_object_set(so, "Enabled", json_new_bool(sc->enabled));
            json_array_append(arr_ds, so);
        }
        json_object_set(root, "DdcSchedules", arr_ds);
    }

    JsonValue *arr_ms = json_new_array();
    if (arr_ms) {
        for (int i = 0; i < s->menu_slider_count && i < MAX_MENU_SLIDER_RULES; i++) {
            const MenuSliderRule *mr = &s->menu_sliders[i];
            JsonValue *mo = json_new_object();
            if (!mo) continue;
            json_object_set(mo, "Id", json_new_string(mr->id));
            json_object_set(mo, "TargetMonitorId", json_new_string(mr->target_monitor_id));
            json_object_set(mo, "Feature", json_new_number((double)mr->feature));
            json_array_append(arr_ms, mo);
        }
        json_object_set(root, "MenuSliders", arr_ms);
    }

    JsonValue *arr_cg = json_new_array();
    if (arr_cg) {
        for (int i = 0; i < s->custom_gamma_count && i < MAX_CUSTOM_GAMMA_FILTERS; i++) {
            const CustomGammaFilter *f = &s->custom_gammas[i];
            JsonValue *fo = json_new_object();
            if (!fo) continue;
            json_object_set(fo, "Id", json_new_string(f->id));
            json_object_set(fo, "Name", json_new_string(f->name));
            json_object_set(fo, "RedPct", json_new_number((double)f->red_pct));
            json_object_set(fo, "GreenPct", json_new_number((double)f->green_pct));
            json_object_set(fo, "BluePct", json_new_number((double)f->blue_pct));
            json_object_set(fo, "GammaX100", json_new_number((double)f->gamma_x100));
            json_object_set(fo, "Invert", json_new_bool(f->invert));
            json_array_append(arr_cg, fo);
        }
        json_object_set(root, "CustomGammaFilters", arr_cg);
    }

    JsonValue *arr_tr = json_new_array();
    if (arr_tr) {
        for (int i = 0; i < s->trigger_count && i < MAX_PRESET_TRIGGERS; i++) {
            const PresetTrigger *t = &s->triggers[i];
            JsonValue *to = json_new_object();
            if (!to) continue;
            json_object_set(to, "Id", json_new_string(t->id));
            json_object_set(to, "PresetId", json_new_string(t->preset_id));
            json_object_set(to, "Type", json_new_number((double)t->type));
            json_object_set(to, "BundleId", json_new_string(t->bundle_id));
            json_object_set(to, "AppName", json_new_string(t->app_name));
            json_object_set(to, "Hour", json_new_number((double)t->hour));
            json_object_set(to, "Minute", json_new_number((double)t->minute));
            json_object_set(to, "DaysMask", json_new_number((double)t->days_mask));
            json_object_set(to, "Enabled", json_new_bool(t->enabled));
            json_array_append(arr_tr, to);
        }
        json_object_set(root, "PresetTriggers", arr_tr);
    }
    return root;
}

static char *read_entire_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || sz > 4 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    if (out_len) *out_len = n;
    return buf;
}

static bool write_json_atomic(const char *path, const char *json_text) {
    if (!path || !*path || !json_text) return false;
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d.%u", path, (int)getpid(), arc4random());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    size_t total = strlen(json_text);
    size_t off = 0;
    while (off < total) {
        ssize_t w = write(fd, json_text + off, total - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return false;
        }
        off += (size_t)w;
    }
    fsync(fd);
    close(fd);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static bool settings_load(AppSettings *s) {
    if (!s) return false;
    settings_get_default(s);
    char path[1024];
    if (!settings_get_path(path, sizeof(path))) return false;

    pthread_mutex_lock(&g_settingsFileMutex);
    char *raw = read_entire_file(path, NULL);
    pthread_mutex_unlock(&g_settingsFileMutex);
    if (!raw) return false;

    JsonValue *root = json_parse(raw);
    free(raw);
    if (!root) return false;
    bool ok = settings_parse_json(root, s, false);
    json_free(root);
    return ok;
}

static bool settings_save(const AppSettings *s) {
    if (!s) return false;
    char path[1024];
    if (!settings_get_path(path, sizeof(path))) return false;
    JsonValue *root = settings_build_json(s);
    if (!root) return false;
    char *text = json_serialize(root);
    json_free(root);
    if (!text) return false;

    pthread_mutex_lock(&g_settingsFileMutex);
    bool ok = write_json_atomic(path, text);
    pthread_mutex_unlock(&g_settingsFileMutex);
    free(text);
    return ok;
}

/* Caller must NOT hold settings_lock(). */
static bool settings_save_locked(const AppSettings *live) {
    if (!live) return false;
    AppSettings *snap = (AppSettings *)malloc(sizeof(AppSettings));
    if (!snap) return false;
    settings_lock();
    *snap = *live;
    settings_unlock();
    bool ok = settings_save(snap);
    free(snap);
    return ok;
}

static bool settings_export_to_file(const AppSettings *s, const char *dest_path) {
    if (!s || !dest_path || !*dest_path) return false;
    JsonValue *root = settings_build_json(s);
    if (!root) return false;
    char *text = json_serialize(root);
    json_free(root);
    if (!text) return false;
    bool ok = write_json_atomic(dest_path, text);
    free(text);
    return ok;
}

static bool settings_import_from_file(const char *src_path, AppSettings *out_s, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!src_path || !*src_path || !out_s) {
        copy_str(err, err_cap, "Invalid file path.");
        return false;
    }
    size_t len = 0;
    char *raw = read_entire_file(src_path, &len);
    if (!raw || len == 0) {
        free(raw);
        copy_str(err, err_cap, "File could not be read or is empty.");
        return false;
    }
    JsonValue *root = json_parse(raw);
    free(raw);
    if (!root) {
        copy_str(err, err_cap, "Invalid JSON syntax.");
        return false;
    }
    if (!settings_parse_json(root, out_s, true)) {
        json_free(root);
        copy_str(err, err_cap, "Not a valid m1ddc Wrapper preferences file.");
        return false;
    }
    json_free(root);
    return true;
}

#ifndef M1DDC_GUI_TEST
static void launch_agent_path(char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (!home || !*home) home = "/tmp";
    snprintf(out, cap, "%s/Library/LaunchAgents/%s.plist", home, APP_BUNDLE_ID);
}

static bool startup_is_enabled(void) {
    char path[1024];
    launch_agent_path(path, sizeof(path));
    return access(path, F_OK) == 0;
}

static bool startup_set(bool enable) {
    char path[1024];
    launch_agent_path(path, sizeof(path));
    if (!enable) {
        return (unlink(path) == 0 || errno == ENOENT);
    }

    const char *home = getenv("HOME");
    if (home && *home) {
        char dir[1024];
        snprintf(dir, sizeof(dir), "%s/Library/LaunchAgents", home);
        mkdir_p(dir);
    }

    char exe[1024] = "";
    uint32_t sz = sizeof(exe);
    if (_NSGetExecutablePath(exe, &sz) != 0) return false;
    char resolved[1024] = "";
    const char *bin_path = realpath(exe, resolved) ? resolved : exe;

    char plist[2048];
    snprintf(plist, sizeof(plist),
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
             "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
             "<plist version=\"1.0\">\n"
             "<dict>\n"
             "  <key>Label</key>\n"
             "  <string>%s</string>\n"
             "  <key>ProgramArguments</key>\n"
             "  <array>\n"
             "    <string>%s</string>\n"
             "    <string>--silent</string>\n"
             "  </array>\n"
             "  <key>RunAtLoad</key>\n"
             "  <true/>\n"
             "  <key>KeepAlive</key>\n"
             "  <false/>\n"
             "</dict>\n"
             "</plist>\n",
             APP_BUNDLE_ID, bin_path);
    return write_json_atomic(path, plist);
}
#endif

/* ============================================================================
 * SECTION 5: DisplayServices Loader, Brightness Math, Monitor Sync & Worker
 * ============================================================================ */

/* Runtime DisplayServices / CoreDisplay bindings for internal/Apple displays */
typedef int  (*pfnDSGetBrightness)(CGDirectDisplayID, float *);
typedef int  (*pfnDSSetBrightness)(CGDirectDisplayID, float);
typedef bool (*pfnDSCanChange)(CGDirectDisplayID);
typedef void (*DSBrightnessCallback)(void *center, void *observer, CFStringRef name,
                                     const void *object, CFDictionaryRef user_info);
typedef int  (*pfnDSRegisterBrightness)(CGDirectDisplayID, void *, DSBrightnessCallback);
typedef int  (*pfnDSUnregisterBrightness)(CGDirectDisplayID, void *);
typedef double (*pfnCDGetUserBri)(CGDirectDisplayID);
typedef void   (*pfnCDSetUserBri)(CGDirectDisplayID, double);

static pthread_once_t g_dsOnce = PTHREAD_ONCE_INIT;
static pfnDSGetBrightness        g_dsGet = NULL;
static pfnDSSetBrightness        g_dsSet = NULL;
static pfnDSCanChange            g_dsCan = NULL;
static pfnDSRegisterBrightness   g_dsReg = NULL;
static pfnDSUnregisterBrightness g_dsUnreg = NULL;
static pfnCDGetUserBri           g_cdGet = NULL;
static pfnCDSetUserBri           g_cdSet = NULL;

static void init_display_services(void) {
    void *ds = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_LAZY);
    if (ds) {
        g_dsGet = (pfnDSGetBrightness)dlsym(ds, "DisplayServicesGetBrightness");
        g_dsSet = (pfnDSSetBrightness)dlsym(ds, "DisplayServicesSetBrightness");
        g_dsCan = (pfnDSCanChange)dlsym(ds, "DisplayServicesCanChangeBrightness");
        g_dsReg = (pfnDSRegisterBrightness)dlsym(ds, "DisplayServicesRegisterForBrightnessChangeNotifications");
        g_dsUnreg = (pfnDSUnregisterBrightness)dlsym(ds, "DisplayServicesUnregisterForBrightnessChangeNotifications");
    }
    void *cd = dlopen("/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay", RTLD_LAZY);
    if (cd) {
        g_cdGet = (pfnCDGetUserBri)dlsym(cd, "CoreDisplay_Display_GetUserBrightness");
        g_cdSet = (pfnCDSetUserBri)dlsym(cd, "CoreDisplay_Display_SetUserBrightness");
    }
}

#ifndef M1DDC_GUI_TEST
static void main_sync_ds_notifications_cb(void *ctx);
static void unregister_all_builtin_brightness_notifications(void);
#endif

static bool native_can_change_brightness(CGDirectDisplayID id, bool is_builtin) {
    pthread_once(&g_dsOnce, init_display_services);
    if (g_dsCan && g_dsCan(id)) return true;
    if (is_builtin && g_dsGet && g_dsSet) return true;
    if (is_builtin && g_cdGet && g_cdSet) return true;
    return false;
}

static bool native_get_brightness_pct(CGDirectDisplayID id, int *out_pct) {
    pthread_once(&g_dsOnce, init_display_services);
    if (g_dsGet) {
        float f = 0.5f;
        if (g_dsGet(id, &f) == 0 && isfinite(f)) {
            int p = (int)lroundf(f * 100.0f);
            if (p < 0) p = 0;
            if (p > 100) p = 100;
            *out_pct = p;
            return true;
        }
    }
    if (g_cdGet) {
        double d = g_cdGet(id);
        if (isfinite(d) && d >= 0.0 && d <= 1.0) {
            int p = (int)llround(d * 100.0);
            if (p < 0) p = 0;
            if (p > 100) p = 100;
            *out_pct = p;
            return true;
        }
    }
    return false;
}

static bool native_set_brightness_pct(CGDirectDisplayID id, int pct) {
    pthread_once(&g_dsOnce, init_display_services);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    float f = (float)pct / 100.0f;
    if (g_dsSet && g_dsSet(id, f) == 0) return true;
    if (g_cdSet) {
        g_cdSet(id, (double)pct / 100.0);
        return true;
    }
    return false;
}

/* SmartTaskbar++ exact DDC scaling & clamping math */
static int ddc_scale_from_raw(uint32_t raw_cur, uint32_t raw_max) {
    if (raw_max == 0) return 50;
    int val;
    if (raw_max == 100) {
        val = (int)raw_cur;
    } else {
        val = (int)(((uint64_t)raw_cur * 100ULL + (raw_max / 2ULL)) / raw_max);
    }
    if (val < 0) val = 0;
    if (val > 100) val = 100;
    return val;
}

static uint32_t ddc_scale_to_raw(int pct, uint32_t raw_max) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (raw_max == 0 || raw_max == 100) return (uint32_t)pct;
    return (uint32_t)(((uint64_t)pct * (uint64_t)raw_max + 50ULL) / 100ULL);
}

static int ddc_compute_next_value(int current_val, int action, int value, int min_val, int max_val) {
    int next = current_val;
    if (action == SHORTCUT_INCREASE) next = current_val + value;
    else if (action == SHORTCUT_DECREASE) next = current_val - value;
    else if (action == SHORTCUT_SET_TO) next = value;
    if (next < min_val) next = min_val;
    if (next > max_val) next = max_val;
    return next;
}

typedef struct {
    bool has_cache;
    int cached_val;
    uint32_t max_val;
    uint64_t last_ms;
    bool pending;
    bool is_set;
    int pending_val;
} DdcContState;

typedef struct {
    bool has_contrast_cache;
    int cached_contrast;
    uint32_t contrast_max;
    uint64_t last_contrast_ms;
    bool pending_contrast;
    bool contrast_is_set;
    int pending_contrast_val;

    bool has_volume_cache;
    int cached_volume;
    uint32_t volume_max;
    uint64_t last_volume_ms;
    bool pending_volume;
    bool volume_is_set;
    int pending_volume_val;

    bool has_power_cache;
    int cached_power;
    bool pending_power;
    int pending_power_action;
    int pending_power_val;

    bool has_mute_cache;
    int cached_mute; /* 1 = muted, 2 = unmuted */
    bool pending_mute;
    int pending_mute_action;
    int pending_mute_val;

    bool pending_input;
    int pending_input_val;

    DdcContState rgb[3]; /* 0: Red (0x16), 1: Green (0x18), 2: Blue (0x1A) */

    uint64_t last_write_ms;
    uint64_t last_native_write_ms;
} DdcExtraState;

static AppSettings *g_settings = NULL;
static MonitorInfo g_monitors[MAX_APP_MONITORS];
static int g_monitorCount = 0;
static int g_targetBrightness[MAX_APP_MONITORS];
static bool g_pendingWrite[MAX_APP_MONITORS];
static DdcExtraState g_extra[MAX_APP_MONITORS];
static long g_monitorGeneration = 0;

static pthread_mutex_t g_cs = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_physLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_workCond = PTHREAD_COND_INITIALIZER;
static pthread_t       g_workerThread;
static bool            g_workerRunning = false;
static bool            g_workerStop = false;
static bool            g_workPending = false;
static bool            g_refreshRequested = false;
static bool            g_refreshScheduleRetry = false;

static bool is_meaningful_serial(const char *s) {
    if (!s || !*s) return false;
    bool all_zero_or_space = true;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] != '0' && s[i] != ' ' && s[i] != '-') {
            all_zero_or_space = false;
            break;
        }
    }
    return !all_zero_or_space;
}

static uint32_t fnv1a_32(const char *s) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

static void build_monitor_ids(MonitorInfo *m) {
    if (m->is_internal) {
        if (m->cg_uuid[0]) {
            snprintf(m->hardware_id, sizeof(m->hardware_id), "INT_%s", m->cg_uuid);
        } else {
            copy_str(m->hardware_id, sizeof(m->hardware_id), "INT_BUILTIN");
        }
        snprintf(m->legacy_id, sizeof(m->legacy_id), "INT_%04X_%04X", m->vendor, m->model);
        return;
    }

    if (is_meaningful_serial(m->alph_num_serial)) {
        char san[64];
        sanitize_id(m->alph_num_serial, san, sizeof(san));
        snprintf(m->hardware_id, sizeof(m->hardware_id), "EXT_%04X_%04X_SN_%s",
                 m->vendor, m->model, san);
        if (m->cg_uuid[0]) {
            snprintf(m->legacy_id, sizeof(m->legacy_id), "EXT_UUID_%s", m->cg_uuid);
        } else if (m->serial != 0) {
            snprintf(m->legacy_id, sizeof(m->legacy_id), "EXT_%04X_%04X_S32_%08X",
                     m->vendor, m->model, m->serial);
        }
    } else if (m->serial != 0) {
        snprintf(m->hardware_id, sizeof(m->hardware_id), "EXT_%04X_%04X_S32_%08X",
                 m->vendor, m->model, m->serial);
        if (m->cg_uuid[0]) {
            snprintf(m->legacy_id, sizeof(m->legacy_id), "EXT_UUID_%s", m->cg_uuid);
        }
    } else if (m->cg_uuid[0]) {
        snprintf(m->hardware_id, sizeof(m->hardware_id), "EXT_UUID_%s", m->cg_uuid);
        if (m->edid_uuid[0]) {
            snprintf(m->legacy_id, sizeof(m->legacy_id), "EXT_%04X_%04X_%s",
                     m->vendor, m->model, m->edid_uuid);
        }
    } else if (m->edid_uuid[0]) {
        snprintf(m->hardware_id, sizeof(m->hardware_id), "EXT_%04X_%04X_%s",
                 m->vendor, m->model, m->edid_uuid);
    } else {
        uint32_t lh = fnv1a_32(m->io_location);
        snprintf(m->hardware_id, sizeof(m->hardware_id), "EXT_%04X_%04X_L%08X",
                 m->vendor, m->model, lh);
    }
}

static void cfstring_to_cstr(CFTypeRef cf, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!cf || CFGetTypeID(cf) != CFStringGetTypeID()) return;
    CFStringGetCString((CFStringRef)cf, out, (CFIndex)cap, kCFStringEncodingUTF8);
}

/* Direct leak-free DDC read/write wrappers using libm1ddc.a I2C primitives */
static bool m1ddc_read_vcp_raw(DDCTransport transport, uint8_t vcp_code, int max_attempts,
                               int *out_cur, int *out_max, bool *out_unsupported) {
    if (out_unsupported) *out_unsupported = false;
    if (transport.service == NULL) return false;

    DDCPacket packet = createDDCPacket(vcp_code);
    prepareDDCRead(&packet);

    for (int attempt = 1; attempt <= max_attempts; attempt++) {
        if (attempt > 1) usleep(DDC_RETRY_WAIT);
        if (performDDCWriteAtChipAddress(transport.service, transport.chipAddress, &packet) != kIOReturnSuccess) {
            continue;
        }
        DDCPacket readPkt;
        memset(&readPkt, 0, sizeof(readPkt));
        readPkt.inputAddr = packet.inputAddr;
        if (performDDCReadAtChipAddress(transport.service, transport.chipAddress, &readPkt) != kIOReturnSuccess) {
            continue;
        }
        DDCReplyStatus st = checkDDCReplyWithInputAddress(readPkt.data, vcp_code, packet.inputAddr);
        if (st == DDC_REPLY_OK) {
            DDCValue val = convertI2CtoDDC((char *)readPkt.data);
            if (val.curValue >= 0) {
                *out_cur = val.curValue;
                *out_max = val.maxValue;
                return true;
            }
        } else if (st == DDC_REPLY_UNSUPPORTED) {
            if (out_unsupported) *out_unsupported = true;
            return false;
        }
    }
    return false;
}

static bool m1ddc_write_vcp_raw(DDCTransport transport, uint8_t vcp_code, uint16_t raw_value) {
    if (transport.service == NULL) return false;
    DDCPacket packet = createDDCPacket(vcp_code);
    prepareDDCWrite(&packet, raw_value);
    IOReturn err = performDDCWriteAtChipAddress(transport.service, transport.chipAddress, &packet);
    return (err == kIOReturnSuccess);
}

static void release_monitor_transports(MonitorInfo *mons, int count) {
    for (int i = 0; i < count; i++) {
        if (mons[i].ddc.service != NULL) {
            CFRelease(mons[i].ddc.service);
            mons[i].ddc.service = NULL;
        }
    }
}

/* Reacquires a fresh IOAVServiceRef for an online or inactive-input monitor under g_physLock. */
static bool reacquire_ddc_transport_locked(int mon_idx, const MonitorInfo *snap, long gen, DDCTransport *out_ddc) {
    pthread_mutex_lock(&g_cs);
    bool stale = (g_monitorGeneration != gen);
    pthread_mutex_unlock(&g_cs);
    if (stale || !snap) return false;

    DDCTransport fresh = { NULL, DDC_CHIP_ADDRESS_DEFAULT };
    id pool = pool_push();

    if (!snap->is_inactive_input && snap->display_id != 0 && snap->io_location[0]) {
        CFStringRef pathStr = CFStringCreateWithCString(kCFAllocatorDefault, snap->io_location, kCFStringEncodingUTF8);
        if (pathStr) {
            io_service_t adapter = IORegistryEntryCopyFromPath(kIOMainPortDefault, pathStr);
            CFRelease(pathStr);
            if (adapter != MACH_PORT_NULL) {
                DisplayInfos di;
                memset(&di, 0, sizeof(di));
                di.id = snap->display_id;
                di.adapter = adapter;
                fresh = getDisplayDDCTransport(&di);
                IOObjectRelease(adapter);
            }
        }
    }

    if (fresh.service == NULL) {
        AVServiceInfos sinks[MAX_AVSERVICES];
        int nb = getAVServiceInfos(sinks, MAX_AVSERVICES);
        for (int k = 0; k < nb; k++) {
            if (sinks[k].edidStatus != kIOReturnSuccess) continue;
            bool match = false;
            if (snap->alph_num_serial[0] && sinks[k].alphNumSerial &&
                strcmp(ns_utf8((id)sinks[k].alphNumSerial), snap->alph_num_serial) == 0 &&
                sinks[k].vendor == snap->vendor && sinks[k].model == snap->model) {
                match = true;
            } else if (snap->registry_id != 0 && sinks[k].registryID == snap->registry_id) {
                match = true;
            } else if (snap->serial != 0 && sinks[k].vendor == snap->vendor &&
                       sinks[k].model == snap->model && sinks[k].serial == snap->serial) {
                match = true;
            }
            if (match) {
                fresh = getAVServiceDDCTransport(&sinks[k]);
                break;
            }
        }
        releaseAVServiceInfos(sinks, nb);
    }

    pool_pop(pool);
    if (fresh.service == NULL) return false;

    pthread_mutex_lock(&g_cs);
    if (g_monitorGeneration == gen && mon_idx >= 0 && mon_idx < g_monitorCount &&
        strcmp(g_monitors[mon_idx].hardware_id, snap->hardware_id) == 0) {
        if (g_monitors[mon_idx].ddc.service != NULL) {
            CFRelease(g_monitors[mon_idx].ddc.service);
        }
        CFRetain(fresh.service);
        g_monitors[mon_idx].ddc = fresh;
        *out_ddc = fresh;
        pthread_mutex_unlock(&g_cs);
        /* g_monitors[mon_idx].ddc owns the CFRetain above; *out_ddc owns the original +1 from Create. */
        return true;
    }
    pthread_mutex_unlock(&g_cs);
    CFRelease(fresh.service);
    return false;
}

static bool ddc_read_vcp_pct_locked(int mon_idx, DDCTransport *io_ddc, const MonitorInfo *snap, long gen,
                                    uint8_t vcp_code, int *out_pct, uint32_t *out_max) {
    int cur = 0, vmax = 0;
    bool unsup = false;
    if (m1ddc_read_vcp_raw(*io_ddc, vcp_code, DDC_READ_ATTEMPTS, &cur, &vmax, &unsup)) {
        if (vmax > 0) {
            *out_pct = ddc_scale_from_raw((uint32_t)cur, (uint32_t)vmax);
            *out_max = (uint32_t)vmax;
            return true;
        }
    }
    if (unsup) return false;

    DDCTransport fresh;
    if (reacquire_ddc_transport_locked(mon_idx, snap, gen, &fresh)) {
        if (io_ddc->service != NULL) CFRelease(io_ddc->service);
        *io_ddc = fresh;
        if (m1ddc_read_vcp_raw(*io_ddc, vcp_code, DDC_READ_ATTEMPTS, &cur, &vmax, &unsup) && vmax > 0) {
            *out_pct = ddc_scale_from_raw((uint32_t)cur, (uint32_t)vmax);
            *out_max = (uint32_t)vmax;
            return true;
        }
    }
    return false;
}

static bool ddc_write_vcp_raw_locked(int mon_idx, DDCTransport *io_ddc, const MonitorInfo *snap, long gen,
                                     uint8_t vcp_code, uint16_t raw_val) {
    if (m1ddc_write_vcp_raw(*io_ddc, vcp_code, raw_val)) return true;
    DDCTransport fresh;
    if (reacquire_ddc_transport_locked(mon_idx, snap, gen, &fresh)) {
        if (io_ddc->service != NULL) CFRelease(io_ddc->service);
        *io_ddc = fresh;
        return m1ddc_write_vcp_raw(*io_ddc, vcp_code, raw_val);
    }
    return false;
}

static const char *gamma_filter_name(int mode) {
    if (mode >= GAMMA_FILTER_CUSTOM_BASE && g_settings) {
        int idx = mode - GAMMA_FILTER_CUSTOM_BASE;
        if (idx >= 0 && idx < g_settings->custom_gamma_count && g_settings->custom_gammas[idx].name[0]) {
            return g_settings->custom_gammas[idx].name;
        }
        return "Custom Filter";
    }
    switch (mode) {
        case GAMMA_FILTER_DARKROOM:    return "Darkroom (Red Invert)";
        case GAMMA_FILTER_INVERT:      return "Classic Invert";
        case GAMMA_FILTER_WARM_EMBER:  return "Warm Ember (1900K)";
        case GAMMA_FILTER_WARM_CANDLE: return "Warm Candle (2700K)";
        case GAMMA_FILTER_MOVIE:       return "Movie Mode";
        default:                       return "Normal (Off)";
    }
}

static void gamma_build_table_with_settings(int mode, int dim_pct, const AppSettings *s,
                                            CGGammaValue *r, CGGammaValue *g, CGGammaValue *b) {
    if (dim_pct < 10) dim_pct = 10;
    if (dim_pct > 100) dim_pct = 100;
    float scale = (float)dim_pct / 100.0f;

    if (mode >= GAMMA_FILTER_CUSTOM_BASE && s) {
        int idx = mode - GAMMA_FILTER_CUSTOM_BASE;
        if (idx >= 0 && idx < s->custom_gamma_count) {
            const CustomGammaFilter *f = &s->custom_gammas[idx];
            float rs = (float)f->red_pct / 100.0f * scale;
            float gs = (float)f->green_pct / 100.0f * scale;
            float bs = (float)f->blue_pct / 100.0f * scale;
            float gv = (float)(f->gamma_x100 > 0 ? f->gamma_x100 : 100) / 100.0f;
            for (int i = 0; i < 256; i++) {
                float x = (float)i / 255.0f;
                float y = f->invert ? (1.0f - powf(x, gv)) : powf(x, gv);
                r[i] = y * rs;
                g[i] = y * gs;
                b[i] = y * bs;
            }
            return;
        }
    }

    for (int i = 0; i < 256; i++) {
        float x = (float)i / 255.0f;
        switch (mode) {
            case GAMMA_FILTER_DARKROOM:
                r[i] = (1.0f - x) * scale;
                g[i] = 0.0f;
                b[i] = 0.0f;
                break;
            case GAMMA_FILTER_INVERT:
                r[i] = (1.0f - x) * scale;
                g[i] = (1.0f - x) * scale;
                b[i] = (1.0f - x) * scale;
                break;
            case GAMMA_FILTER_WARM_EMBER:
                r[i] = x * scale;
                g[i] = x * 0.48f * scale;
                b[i] = x * 0.14f * scale;
                break;
            case GAMMA_FILTER_WARM_CANDLE:
                r[i] = x * scale;
                g[i] = x * 0.68f * scale;
                b[i] = x * 0.36f * scale;
                break;
            case GAMMA_FILTER_MOVIE:
                r[i] = powf(x, 0.95f) * scale;
                g[i] = powf(x, 1.02f) * 0.85f * scale;
                b[i] = powf(x, 1.08f) * 0.62f * scale;
                break;
            default:
                r[i] = x * scale;
                g[i] = x * scale;
                b[i] = x * scale;
                break;
        }
    }
}

static void gamma_build_table(int mode, int dim_pct, CGGammaValue *r, CGGammaValue *g, CGGammaValue *b) {
    gamma_build_table_with_settings(mode, dim_pct, g_settings, r, g, b);
}

#ifndef M1DDC_GUI_TEST
static bool g_gammaActiveAny = false;

static void gamma_reapply_all_monitors(void) {
    MonitorInfo live[MAX_APP_MONITORS];
    int n = 0;
    bool any_non_default = false;
    pthread_mutex_lock(&g_cs);
    n = g_monitorCount;
    if (n > MAX_APP_MONITORS) n = MAX_APP_MONITORS;
    for (int i = 0; i < n; i++) {
        live[i] = g_monitors[i];
        int dim = (live[i].gamma_dim_pct >= 10 && live[i].gamma_dim_pct <= 100) ? live[i].gamma_dim_pct : 100;
        if (live[i].display_id != 0 && (live[i].gamma_filter != GAMMA_FILTER_NONE || dim < 100)) {
            any_non_default = true;
        }
    }
    pthread_mutex_unlock(&g_cs);

    if (!any_non_default) {
        if (g_gammaActiveAny) {
            CGDisplayRestoreColorSyncSettings();
            g_gammaActiveAny = false;
        }
        return;
    }

    for (int i = 0; i < n; i++) {
        if (live[i].display_id == 0) continue;
        int dim = (live[i].gamma_dim_pct >= 10 && live[i].gamma_dim_pct <= 100) ? live[i].gamma_dim_pct : 100;
        CGGammaValue r[256], g[256], b[256];
        gamma_build_table(live[i].gamma_filter, dim, r, g, b);
        CGSetDisplayTransferByTable(live[i].display_id, 256, r, g, b);
    }
    g_gammaActiveAny = true;
}

static void gamma_restore_all(void) {
    if (g_gammaActiveAny) {
        CGDisplayRestoreColorSyncSettings();
        g_gammaActiveAny = false;
    }
}

/* Optional macOS System Color Filters (UniversalAccess Grayscale stacking) */
typedef Boolean (*fn_UAGrayscaleIsEnabled)(void);
typedef void (*fn_UAGrayscaleSetEnabled)(Boolean);
static fn_UAGrayscaleIsEnabled g_uaGrayGet = NULL;
static fn_UAGrayscaleSetEnabled g_uaGraySet = NULL;
static pthread_once_t g_uaOnce = PTHREAD_ONCE_INIT;
static bool g_sysGrayscaleOwned = false;

static void init_universal_access_symbols(void) {
    void *h = dlopen("/System/Library/PrivateFrameworks/UniversalAccess.framework/UniversalAccess", RTLD_LAZY);
    if (!h) h = RTLD_DEFAULT;
    g_uaGrayGet = (fn_UAGrayscaleIsEnabled)dlsym(h, "UAGrayscaleIsEnabled");
    g_uaGraySet = (fn_UAGrayscaleSetEnabled)dlsym(h, "UAGrayscaleSetEnabled");
}

static bool sysfilter_is_available(void) {
    pthread_once(&g_uaOnce, init_universal_access_symbols);
    return (g_uaGrayGet != NULL && g_uaGraySet != NULL);
}

static bool sysfilter_is_grayscale(void) {
    if (!sysfilter_is_available()) return false;
    return g_uaGrayGet() != 0;
}

static void sysfilter_set_grayscale(bool on) {
    if (!sysfilter_is_available()) return;
    g_uaGraySet(on ? TRUE : FALSE);
    g_sysGrayscaleOwned = on;
}

static void sysfilter_restore_if_owned(void) {
    if (g_sysGrayscaleOwned && sysfilter_is_available()) {
        g_uaGraySet(FALSE);
        g_sysGrayscaleOwned = false;
    }
}

/* Optional Night Shift override via CoreBrightness CBBlueLightClient */
typedef struct {
    BOOL active;
    BOOL enabled;
    BOOL sunSchedulePermitted;
    int mode;
    char pad[64];
} CBStatusBuf;

static id g_cbClient = nil;
static pthread_once_t g_cbOnce = PTHREAD_ONCE_INIT;
static bool g_nsOverridden = false;
static bool g_nsWasEnabled = false;

static void init_core_brightness(void) {
    dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_LAZY);
    Class cls = objc_getClass("CBBlueLightClient");
    if (cls) {
        g_cbClient = msg0(msg0((id)cls, "alloc"), "init");
    }
}

static void nightshift_set_override(bool disable_now) {
    pthread_once(&g_cbOnce, init_core_brightness);
    if (!g_cbClient) return;
    if (disable_now) {
        if (!g_nsOverridden) {
            CBStatusBuf st;
            memset(&st, 0, sizeof(st));
            BOOL ok = ((BOOL (*)(id, SEL, void *))(void *)objc_msgSend)(
                g_cbClient, S("getBlueLightStatus:"), &st);
            if (ok) {
                g_nsWasEnabled = (st.enabled != 0);
                g_nsOverridden = true;
                if (g_nsWasEnabled) {
                    ((BOOL (*)(id, SEL, BOOL))(void *)objc_msgSend)(g_cbClient, S("setEnabled:"), NO);
                }
            }
        }
    } else if (g_nsOverridden) {
        if (g_nsWasEnabled) {
            ((BOOL (*)(id, SEL, BOOL))(void *)objc_msgSend)(g_cbClient, S("setEnabled:"), YES);
        }
        g_nsOverridden = false;
        g_nsWasEnabled = false;
    }
}

static void nightshift_restore_if_owned(void) {
    nightshift_set_override(false);
}
#else
static void gamma_reapply_all_monitors(void) {}
#endif

static int find_matching_known_monitor_locked(const MonitorInfo *m) {
    if (!g_settings || !m) return -1;
    for (int k = 0; k < g_settings->known_monitor_count; k++) {
        const KnownMonitorEntry *km = &g_settings->known_monitors[k];
        if (strcasecmp(km->hardware_id, m->hardware_id) == 0) return k;
    }
    for (int k = 0; k < g_settings->known_monitor_count; k++) {
        const KnownMonitorEntry *km = &g_settings->known_monitors[k];
        if (m->is_internal && km->is_internal) return k;
        if (m->legacy_id[0] &&
            (strcasecmp(km->hardware_id, m->legacy_id) == 0 ||
             (km->legacy_id[0] && strcasecmp(km->legacy_id, m->legacy_id) == 0))) {
            return k;
        }
        if (m->cg_uuid[0] && km->cg_uuid[0] && strcasecmp(km->cg_uuid, m->cg_uuid) == 0) {
            return k;
        }
        if (is_meaningful_serial(m->alph_num_serial) && km->alph_num_serial[0] &&
            strcasecmp(km->alph_num_serial, m->alph_num_serial) == 0 &&
            km->vendor == m->vendor && km->model == m->model) {
            return k;
        }
    }
    return -1;
}

static uint32_t slider_bit_for_feature(int feature) {
    switch (feature) {
        case DDC_FEATURE_BRIGHTNESS: return SLIDER_BRIGHTNESS;
        case DDC_FEATURE_CONTRAST:   return SLIDER_CONTRAST;
        case DDC_FEATURE_VOLUME:     return SLIDER_VOLUME;
        case DDC_FEATURE_RED:        return SLIDER_RED;
        case DDC_FEATURE_GREEN:      return SLIDER_GREEN;
        case DDC_FEATURE_BLUE:       return SLIDER_BLUE;
        case DDC_FEATURE_GAMMA_DIM:  return SLIDER_GAMMA_DIM;
        default:                     return 0;
    }
}

static bool monitor_matches_target(const MonitorInfo *m, const char *target_id);

static uint32_t lookup_known_slider_mask(const MonitorInfo *m) {
    if (!g_settings || !m) return SLIDER_BRIGHTNESS;
    settings_lock();
    int k = find_matching_known_monitor_locked(m);
    uint32_t mask = (k >= 0) ? g_settings->known_monitors[k].enabled_sliders : SLIDER_BRIGHTNESS;
    for (int i = 0; i < g_settings->menu_slider_count; i++) {
        const MenuSliderRule *mr = &g_settings->menu_sliders[i];
        if (monitor_matches_target(m, mr->target_monitor_id)) {
            mask |= slider_bit_for_feature(mr->feature);
        }
    }
    settings_unlock();
    return mask;
}

static bool is_monitor_referenced_in_rules_locked(const KnownMonitorEntry *km) {
    if (!g_settings || !km) return false;
    for (int i = 0; i < g_settings->shortcut_count; i++) {
        const char *tid = g_settings->shortcuts[i].target_monitor_id;
        if (strcasecmp(tid, km->hardware_id) == 0 ||
            (km->legacy_id[0] && strcasecmp(tid, km->legacy_id) == 0)) {
            return true;
        }
    }
    for (int i = 0; i < g_settings->app_preset_count; i++) {
        const char *tid = g_settings->app_presets[i].target_monitor_id;
        if (strcasecmp(tid, km->hardware_id) == 0 ||
            (km->legacy_id[0] && strcasecmp(tid, km->legacy_id) == 0)) {
            return true;
        }
    }
    for (int i = 0; i < g_settings->schedule_count; i++) {
        const char *tid = g_settings->schedules[i].target_monitor_id;
        if (strcasecmp(tid, km->hardware_id) == 0 ||
            (km->legacy_id[0] && strcasecmp(tid, km->legacy_id) == 0)) {
            return true;
        }
    }
    for (int i = 0; i < g_settings->menu_slider_count; i++) {
        const char *tid = g_settings->menu_sliders[i].target_monitor_id;
        if (strcasecmp(tid, km->hardware_id) == 0 ||
            (km->legacy_id[0] && strcasecmp(tid, km->legacy_id) == 0)) {
            return true;
        }
    }
    return false;
}

static void migrate_monitor_id_in_rules_locked(const char *old_id, const char *new_id) {
    if (!g_settings || !old_id || !*old_id || !new_id || !*new_id) return;
    for (int s = 0; s < g_settings->shortcut_count; s++) {
        if (strcasecmp(g_settings->shortcuts[s].target_monitor_id, old_id) == 0) {
            copy_str(g_settings->shortcuts[s].target_monitor_id,
                     sizeof(g_settings->shortcuts[s].target_monitor_id), new_id);
        }
    }
    for (int p = 0; p < g_settings->app_preset_count; p++) {
        if (strcasecmp(g_settings->app_presets[p].target_monitor_id, old_id) == 0) {
            copy_str(g_settings->app_presets[p].target_monitor_id,
                     sizeof(g_settings->app_presets[p].target_monitor_id), new_id);
        }
    }
    for (int sc = 0; sc < g_settings->schedule_count; sc++) {
        if (strcasecmp(g_settings->schedules[sc].target_monitor_id, old_id) == 0) {
            copy_str(g_settings->schedules[sc].target_monitor_id,
                     sizeof(g_settings->schedules[sc].target_monitor_id), new_id);
        }
    }
    for (int ms = 0; ms < g_settings->menu_slider_count; ms++) {
        if (strcasecmp(g_settings->menu_sliders[ms].target_monitor_id, old_id) == 0) {
            copy_str(g_settings->menu_sliders[ms].target_monitor_id,
                     sizeof(g_settings->menu_sliders[ms].target_monitor_id), new_id);
        }
    }
}

static void sync_detected_monitors_with_settings(MonitorInfo *mons, int count) {
    if (!g_settings) return;
    char now_iso[64];
    format_now_utc_iso(now_iso, sizeof(now_iso));
    bool changed = false;
    bool matched_known[MAX_KNOWN_MONITORS];
    memset(matched_known, 0, sizeof(matched_known));

    settings_lock();
    for (int i = 0; i < count; i++) {
        MonitorInfo *m = &mons[i];
        int match = find_matching_known_monitor_locked(m);

        if (match >= 0) {
            matched_known[match] = true;
            KnownMonitorEntry *km = &g_settings->known_monitors[match];

            /* If canonical ID upgraded (e.g. from UUID to serial), migrate all rule targets automatically. */
            if (strcmp(km->hardware_id, m->hardware_id) != 0) {
                migrate_monitor_id_in_rules_locked(km->hardware_id, m->hardware_id);
                copy_str(km->hardware_id, sizeof(km->hardware_id), m->hardware_id);
                changed = true;
            }
            if (m->legacy_id[0] && strcmp(km->legacy_id, m->legacy_id) != 0) {
                copy_str(km->legacy_id, sizeof(km->legacy_id), m->legacy_id);
                changed = true;
            }
            if (m->cg_uuid[0] && strcmp(km->cg_uuid, m->cg_uuid) != 0) {
                copy_str(km->cg_uuid, sizeof(km->cg_uuid), m->cg_uuid);
                changed = true;
            }
            if (m->edid_uuid[0] && strcmp(km->edid_uuid, m->edid_uuid) != 0) {
                copy_str(km->edid_uuid, sizeof(km->edid_uuid), m->edid_uuid);
                changed = true;
            }
            if (m->alph_num_serial[0] && strcmp(km->alph_num_serial, m->alph_num_serial) != 0) {
                copy_str(km->alph_num_serial, sizeof(km->alph_num_serial), m->alph_num_serial);
                changed = true;
            }
            if (km->vendor != m->vendor || km->model != m->model || km->serial != m->serial) {
                km->vendor = m->vendor;
                km->model = m->model;
                km->serial = m->serial;
                changed = true;
            }
            if (strcmp(km->device_name, m->device_name) != 0) {
                copy_str(km->device_name, sizeof(km->device_name), m->device_name);
                changed = true;
            }
            if (m->model_name[0] && strcmp(km->system_model_name, m->model_name) != 0) {
                copy_str(km->system_model_name, sizeof(km->system_model_name), m->model_name);
                changed = true;
            }
            if (!m->has_ddc_read && !m->is_internal && !m->uses_display_services && km->last_brightness >= 0) {
                m->current_brightness = km->last_brightness;
            } else if (km->last_brightness != m->current_brightness) {
                km->last_brightness = m->current_brightness;
                changed = true;
            }
            if (strcmp(km->last_seen, now_iso) != 0) {
                copy_str(km->last_seen, sizeof(km->last_seen), now_iso);
                changed = true;
            }
            if (m->is_internal || km->is_internal) {
                km->nickname[0] = '\0';
                m->nickname[0] = '\0';
                copy_str(m->display_name, sizeof(m->display_name), m->model_name);
                copy_str(km->display_name, sizeof(km->display_name), km->system_model_name);
            } else {
                if (km->nickname[0]) {
                    copy_str(m->nickname, sizeof(m->nickname), km->nickname);
                    copy_str(m->display_name, sizeof(m->display_name), km->nickname);
                } else {
                    copy_str(m->display_name, sizeof(m->display_name), m->model_name);
                }
                copy_str(km->display_name, sizeof(km->display_name),
                         km->nickname[0] ? km->nickname : km->system_model_name);
            }
            m->enabled_sliders = km->enabled_sliders;
            m->gamma_filter = km->gamma_filter;
            m->gamma_dim_pct = (km->gamma_dim_pct >= 10 && km->gamma_dim_pct <= 100) ? km->gamma_dim_pct : 100;
        } else if (g_settings->known_monitor_count < MAX_KNOWN_MONITORS) {
            int newIdx = g_settings->known_monitor_count++;
            matched_known[newIdx] = true;
            KnownMonitorEntry *km = &g_settings->known_monitors[newIdx];
            memset(km, 0, sizeof(*km));
            copy_str(km->hardware_id, sizeof(km->hardware_id), m->hardware_id);
            copy_str(km->legacy_id, sizeof(km->legacy_id), m->legacy_id);
            copy_str(km->cg_uuid, sizeof(km->cg_uuid), m->cg_uuid);
            copy_str(km->edid_uuid, sizeof(km->edid_uuid), m->edid_uuid);
            copy_str(km->alph_num_serial, sizeof(km->alph_num_serial), m->alph_num_serial);
            km->vendor = m->vendor;
            km->model = m->model;
            km->serial = m->serial;
            copy_str(km->device_name, sizeof(km->device_name), m->device_name);
            copy_str(km->system_model_name, sizeof(km->system_model_name), m->model_name);
            km->is_internal = m->is_internal;
            km->last_brightness = m->current_brightness;
            km->enabled_sliders = SLIDER_BRIGHTNESS;
            km->gamma_filter = GAMMA_FILTER_NONE;
            km->gamma_dim_pct = 100;
            m->enabled_sliders = km->enabled_sliders;
            m->gamma_filter = km->gamma_filter;
            m->gamma_dim_pct = km->gamma_dim_pct;
            copy_str(km->first_seen, sizeof(km->first_seen), now_iso);
            copy_str(km->last_seen, sizeof(km->last_seen), now_iso);
            copy_str(km->display_name, sizeof(km->display_name), km->system_model_name);
            changed = true;
        }
    }

    /* Auto-prune offline uncustomized ghost entries when live displays are present */
    if (count > 0) {
        int dst = 0;
        for (int k = 0; k < g_settings->known_monitor_count; k++) {
            const KnownMonitorEntry *km = &g_settings->known_monitors[k];
            bool customized = (km->nickname[0] != '\0' ||
                               km->enabled_sliders != SLIDER_BRIGHTNESS ||
                               km->gamma_filter != GAMMA_FILTER_NONE ||
                               (km->gamma_dim_pct >= 10 && km->gamma_dim_pct < 100) ||
                               is_monitor_referenced_in_rules_locked(km));
            if (matched_known[k] || customized) {
                if (dst != k) g_settings->known_monitors[dst] = g_settings->known_monitors[k];
                dst++;
            } else {
                changed = true;
            }
        }
        g_settings->known_monitor_count = dst;
    }
    settings_unlock();

    if (changed) {
        settings_save_locked(g_settings);
    }
}

/* Enumerates online CoreGraphics displays + inactive AVService sinks, leak-free. */
static void brightness_refresh_monitors_internal(bool *out_any_ddc_read_failed) {
    if (out_any_ddc_read_failed) *out_any_ddc_read_failed = false;

    MonitorInfo *detected = (MonitorInfo *)calloc(MAX_APP_MONITORS, sizeof(MonitorInfo));
    if (!detected) return;
    int detected_count = 0;

    id pool = pool_push();

    CGDisplayCount cgCount = 0;
    CGDirectDisplayID cgIds[MAX_APP_MONITORS];
    if (CGGetOnlineDisplayList(MAX_APP_MONITORS, cgIds, &cgCount) != kCGErrorSuccess) {
        cgCount = 0;
    }

    for (CGDisplayCount i = 0; i < cgCount && detected_count < MAX_APP_MONITORS; i++) {
        CGDirectDisplayID did = cgIds[i];
        bool is_builtin = CGDisplayIsBuiltin(did) != 0;

        CFDictionaryRef infoDict = CoreDisplay_DisplayCreateInfoDictionary(did);
        if (!infoDict && !is_builtin) continue;

        MonitorInfo m;
        memset(&m, 0, sizeof(m));
        m.display_id = did;
        m.is_internal = is_builtin;
        m.vendor = CGDisplayVendorNumber(did);
        m.model = CGDisplayModelNumber(did);
        m.serial = CGDisplaySerialNumber(did);
        m.min_brightness = 0;
        m.max_brightness = 100;
        m.current_brightness = 50;

        if (infoDict) {
            CFTypeRef uuidVal = CFDictionaryGetValue(infoDict, CFSTR("kCGDisplayUUID"));
            cfstring_to_cstr(uuidVal, m.cg_uuid, sizeof(m.cg_uuid));
            CFTypeRef locVal = CFDictionaryGetValue(infoDict, CFSTR("IODisplayLocation"));
            cfstring_to_cstr(locVal, m.io_location, sizeof(m.io_location));
            CFRelease(infoDict);
        }

        if (!m.is_internal && (!m.cg_uuid[0] || !m.io_location[0])) {
            continue; /* Skip virtual/AirPlay/Sidecar displays without IODisplayLocation */
        }

        io_service_t adapter = MACH_PORT_NULL;
        if (m.io_location[0]) {
            CFStringRef locStr = CFStringCreateWithCString(kCFAllocatorDefault, m.io_location, kCFStringEncodingUTF8);
            if (locStr) {
                adapter = IORegistryEntryCopyFromPath(kIOMainPortDefault, locStr);
                CFRelease(locStr);
            }
        }

        if (adapter != MACH_PORT_NULL) {
            CFTypeRef edidCF = IORegistryEntrySearchCFProperty(
                adapter, kIOServicePlane, CFSTR("EDID UUID"),
                kCFAllocatorDefault, kIORegistryIterateRecursively);
            cfstring_to_cstr(edidCF, m.edid_uuid, sizeof(m.edid_uuid));
            if (edidCF) CFRelease(edidCF);

            CFTypeRef attrsCF = IORegistryEntrySearchCFProperty(
                adapter, kIOServicePlane, CFSTR("DisplayAttributes"),
                kCFAllocatorDefault, kIORegistryIterateRecursively);
            if (attrsCF && CFGetTypeID(attrsCF) == CFDictionaryGetTypeID()) {
                CFDictionaryRef prod = (CFDictionaryRef)CFDictionaryGetValue(
                    (CFDictionaryRef)attrsCF, CFSTR("ProductAttributes"));
                if (prod && CFGetTypeID(prod) == CFDictionaryGetTypeID()) {
                    cfstring_to_cstr(CFDictionaryGetValue(prod, CFSTR("ProductName")),
                                     m.model_name, sizeof(m.model_name));
                    cfstring_to_cstr(CFDictionaryGetValue(prod, CFSTR("AlphanumericSerialNumber")),
                                     m.alph_num_serial, sizeof(m.alph_num_serial));
                }
            }
            if (attrsCF) CFRelease(attrsCF);

            if (!m.is_internal) {
                DisplayInfos di;
                memset(&di, 0, sizeof(di));
                di.id = did;
                di.adapter = adapter;
                m.ddc = getDisplayDDCTransport(&di);
            }
            IOObjectRelease(adapter);
        }

        if (m.is_internal) {
            if (!native_can_change_brightness(did, true)) continue;
            m.uses_display_services = true;
            if (!m.model_name[0]) copy_str(m.model_name, sizeof(m.model_name), "Built-in Display");
            copy_str(m.device_name, sizeof(m.device_name), "Built-in Screen");
            int pct = 50;
            if (native_get_brightness_pct(did, &pct)) {
                m.current_brightness = pct;
                m.has_ddc_read = true;
            }
        } else if (m.ddc.service != NULL) {
            if (!m.model_name[0]) {
                snprintf(m.model_name, sizeof(m.model_name), "External Monitor %d", detected_count + 1);
            }
            snprintf(m.device_name, sizeof(m.device_name), "External DDC (ID %u)", did);
        } else if (native_can_change_brightness(did, false)) {
            /* Apple Studio Display / Pro Display XDR / USB HID display */
            m.uses_display_services = true;
            if (!m.model_name[0]) {
                snprintf(m.model_name, sizeof(m.model_name), "Apple External Display %d", detected_count + 1);
            }
            snprintf(m.device_name, sizeof(m.device_name), "Native USB/HID (ID %u)", did);
            int pct = 50;
            if (native_get_brightness_pct(did, &pct)) {
                m.current_brightness = pct;
                m.has_ddc_read = true;
            }
        } else {
            continue; /* Uncontrollable non-DDC display */
        }

        copy_str(m.display_name, sizeof(m.display_name), m.model_name);
        build_monitor_ids(&m);

        /* Disambiguate if two connected monitors emit identical serials */
        for (int prev = 0; prev < detected_count; prev++) {
            if (strcasecmp(detected[prev].hardware_id, m.hardware_id) == 0) {
                char suffix[32];
                if (m.cg_uuid[0]) {
                    char su[16];
                    sanitize_id(m.cg_uuid, su, sizeof(su));
                    snprintf(suffix, sizeof(suffix), "_%.8s", su);
                } else {
                    snprintf(suffix, sizeof(suffix), "_%d", detected_count);
                }
                size_t cur_len = strlen(m.hardware_id);
                if (cur_len + strlen(suffix) < sizeof(m.hardware_id)) {
                    strcat(m.hardware_id, suffix);
                }
                break;
            }
        }

        detected[detected_count++] = m;
    }

    /* Check direct external AVServices for monitors connected via USB-C/DP showing another input */
    AVServiceInfos sinks[MAX_APP_MONITORS];
    int nbSinks = getAVServiceInfos(sinks, MAX_APP_MONITORS);
    for (int s = 0; s < nbSinks && detected_count < MAX_APP_MONITORS; s++) {
        if (sinks[s].edidStatus != kIOReturnSuccess) continue;

        const char *sn_s = sinks[s].alphNumSerial ? ns_utf8((id)sinks[s].alphNumSerial) : "";
        bool already_online = false;
        for (int j = 0; j < detected_count; j++) {
            if (detected[j].is_internal) continue;
            if (is_meaningful_serial(sn_s) && detected[j].alph_num_serial[0] &&
                strcmp(sn_s, detected[j].alph_num_serial) == 0 &&
                sinks[s].vendor == detected[j].vendor && sinks[s].model == detected[j].model) {
                detected[j].registry_id = sinks[s].registryID;
                already_online = true;
                break;
            }
            if (sinks[s].vendor == detected[j].vendor && sinks[s].model == detected[j].model &&
                sinks[s].serial != 0 && sinks[s].serial == detected[j].serial) {
                detected[j].registry_id = sinks[s].registryID;
                already_online = true;
                break;
            }
        }
        if (already_online) continue;

        DDCTransport tr = getAVServiceDDCTransport(&sinks[s]);
        if (tr.service == NULL) continue;

        MonitorInfo m;
        memset(&m, 0, sizeof(m));
        m.is_inactive_input = true;
        m.registry_id = sinks[s].registryID;
        m.ddc = tr;
        m.vendor = sinks[s].vendor;
        m.model = sinks[s].model;
        m.serial = sinks[s].serial;
        m.min_brightness = 0;
        m.max_brightness = 100;
        m.current_brightness = 50;
        copy_str(m.alph_num_serial, sizeof(m.alph_num_serial), sn_s);
        const char *pn = sinks[s].productName ? ns_utf8((id)sinks[s].productName) : "";
        copy_str(m.model_name, sizeof(m.model_name), *pn ? pn : "External Display");
        copy_str(m.device_name, sizeof(m.device_name), "External DDC (Other Input)");
        copy_str(m.display_name, sizeof(m.display_name), m.model_name);
        build_monitor_ids(&m);
        detected[detected_count++] = m;
    }
    releaseAVServiceInfos(sinks, nbSinks);
    pool_pop(pool);

    /* Read initial VCP 0x10 luminance for DDC monitors under g_physLock */
    pthread_mutex_lock(&g_physLock);

    /* Invalidate generation BEFORE replacing transports so worker skips stale snapshots */
    pthread_mutex_lock(&g_cs);
    g_monitorGeneration++;
    pthread_mutex_unlock(&g_cs);

    for (int i = 0; i < detected_count; i++) {
        MonitorInfo *m = &detected[i];
        if (m->is_internal || m->uses_display_services || m->ddc.service == NULL) continue;
        int cur = 0, vmax = 0;
        bool unsup = false;
        int attempts = m->is_inactive_input ? 2 : DDC_READ_ATTEMPTS;
        if (m1ddc_read_vcp_raw(m->ddc, VCP_LUMINANCE, attempts, &cur, &vmax, &unsup) && vmax > 0) {
            m->current_brightness = ddc_scale_from_raw((uint32_t)cur, (uint32_t)vmax);
            m->max_brightness = vmax;
            m->has_ddc_read = true;
            m->ddc_unavailable = false;
            m->ddc_error[0] = '\0';
        } else {
            m->ddc_unavailable = true;
            if (unsup) {
                copy_str(m->ddc_error, sizeof(m->ddc_error),
                         "DDC/CI brightness (VCP 0x10) is not supported by this display.");
            } else if (m->is_inactive_input) {
                copy_str(m->ddc_error, sizeof(m->ddc_error),
                         "No DDC/CI response on inactive input (monitor may be asleep or ignoring DDC).");
            } else {
                copy_str(m->ddc_error, sizeof(m->ddc_error),
                         "DDC/CI unavailable: no valid reply from monitor (check if DDC/CI is enabled in OSD).");
            }
            if (!unsup && !m->is_inactive_input && out_any_ddc_read_failed) {
                *out_any_ddc_read_failed = true;
            }
            app_log("DDC initial read failed for '%s' (id=%s unsup=%d)", m->model_name, m->hardware_id, unsup);
        }

        /* Read initial values only for enabled extra sliders */
        uint32_t slMask = lookup_known_slider_mask(m);
        static const struct { uint32_t bit; uint8_t vcp; } extraDefs[] = {
            { SLIDER_CONTRAST, VCP_CONTRAST },
            { SLIDER_VOLUME,   VCP_VOLUME },
            { SLIDER_RED,      VCP_RED },
            { SLIDER_GREEN,    VCP_GREEN },
            { SLIDER_BLUE,     VCP_BLUE }
        };
        int *extraDsts[] = {
            &m->current_contrast, &m->current_volume,
            &m->current_red, &m->current_green, &m->current_blue
        };
        for (size_t e = 0; e < sizeof(extraDefs) / sizeof(extraDefs[0]); e++) {
            *extraDsts[e] = 50;
            if (!(slMask & extraDefs[e].bit)) continue;
            int ec = 0, em = 0;
            bool eunsup = false;
            if (m1ddc_read_vcp_raw(m->ddc, extraDefs[e].vcp, 2, &ec, &em, &eunsup) && em > 0) {
                *extraDsts[e] = ddc_scale_from_raw((uint32_t)ec, (uint32_t)em);
            } else {
                m->extra_unavail_mask |= extraDefs[e].bit;
            }
        }
    }

    /* Merge nicknames & KnownMonitors */
    sync_detected_monitors_with_settings(detected, detected_count);

    /* Publish new monitor list while preserving contrast/volume/power/mute caches */
    pthread_mutex_lock(&g_cs);
    DdcExtraState new_extra[MAX_APP_MONITORS];
    memset(new_extra, 0, sizeof(new_extra));

    for (int i = 0; i < detected_count; i++) {
        for (int old = 0; old < g_monitorCount; old++) {
            if (strcasecmp(g_monitors[old].hardware_id, detected[i].hardware_id) == 0 ||
                (detected[i].legacy_id[0] && strcasecmp(g_monitors[old].hardware_id, detected[i].legacy_id) == 0)) {
                new_extra[i] = g_extra[old];
                new_extra[i].pending_contrast = false;
                new_extra[i].pending_volume = false;
                new_extra[i].pending_power = false;
                new_extra[i].pending_mute = false;
                new_extra[i].pending_input = false;
                new_extra[i].last_contrast_ms = 0;
                new_extra[i].last_volume_ms = 0;
                for (int ch = 0; ch < 3; ch++) {
                    new_extra[i].rgb[ch].pending = false;
                    new_extra[i].rgb[ch].last_ms = 0;
                }
                if (!detected[i].has_ddc_read && !detected[i].is_internal && !detected[i].uses_display_services) {
                    detected[i].current_brightness = g_monitors[old].current_brightness;
                }
                break;
            }
        }
    }

    release_monitor_transports(g_monitors, g_monitorCount);
    memset(g_monitors, 0, sizeof(g_monitors));
    if (detected_count > 0) {
        memcpy(g_monitors, detected, sizeof(MonitorInfo) * (size_t)detected_count);
    }
    memcpy(g_extra, new_extra, sizeof(g_extra));
    g_monitorCount = detected_count;
    for (int i = 0; i < g_monitorCount; i++) {
        g_targetBrightness[i] = g_monitors[i].current_brightness;
        g_pendingWrite[i] = false;
        app_log("mon[%d] id='%s' name='%s' bri=%d max=%d",
                i, g_monitors[i].hardware_id, g_monitors[i].display_name,
                g_monitors[i].current_brightness, g_monitors[i].max_brightness);
    }
    pthread_mutex_unlock(&g_cs);
    pthread_mutex_unlock(&g_physLock);

    free(detected);
#ifndef M1DDC_GUI_TEST
    dispatch_async_f(dispatch_get_main_queue(), NULL, main_sync_ds_notifications_cb);
#endif
    gamma_reapply_all_monitors();
}

static void process_ddc_continuous_locked(int mon_idx, DDCTransport *io_ddc, const MonitorInfo *snap, long gen,
                                          uint8_t vcp_code, const char *label,
                                          bool has_cache, int cached_val, uint32_t cached_max, uint64_t last_ms,
                                          bool is_set, int pending_val,
                                          int *out_new_val, uint32_t *out_new_max, bool *out_updated) {
    *out_updated = false;
    uint64_t now = monotonic_ms();
    uint32_t vcp_max = (cached_max > 0) ? cached_max : 100;
    int base_val = cached_val;

    if (!is_set) {
        if (!has_cache || (now - last_ms) > 2000ULL) {
            int hw_pct = 0;
            uint32_t hw_max = 100;
            if (ddc_read_vcp_pct_locked(mon_idx, io_ddc, snap, gen, vcp_code, &hw_pct, &hw_max)) {
                base_val = hw_pct;
                vcp_max = hw_max;
            } else if (!has_cache) {
                app_log("Worker: mon[%d] %s VCP 0x%02X read failed/unsupported", mon_idx, label, vcp_code);
                return;
            }
        }
    } else if (!has_cache) {
        int hw_pct = 0;
        uint32_t hw_max = 100;
        if (ddc_read_vcp_pct_locked(mon_idx, io_ddc, snap, gen, vcp_code, &hw_pct, &hw_max)) {
            vcp_max = hw_max;
        }
    }

    int target = is_set ? pending_val : (base_val + pending_val);
    if (target < 0) target = 0;
    if (target > 100) target = 100;

    uint16_t raw = (uint16_t)ddc_scale_to_raw(target, vcp_max);
    bool ok = ddc_write_vcp_raw_locked(mon_idx, io_ddc, snap, gen, vcp_code, raw);
    app_log("Worker: mon[%d] %s (0x%02X) target=%d raw=%u ok=%d", mon_idx, label, vcp_code, target, raw, ok);
    if (ok) {
        *out_new_val = target;
        *out_new_max = vcp_max;
        *out_updated = true;
    }
}

static void pace_monitor_bus(uint64_t *last_write_ms) {
    uint64_t now = monotonic_ms();
    if (*last_write_ms != 0 && now >= *last_write_ms) {
        uint64_t elapsed = now - *last_write_ms;
        if (elapsed < 30ULL) {
            usleep((useconds_t)((30ULL - elapsed) * 1000ULL));
        }
    }
    *last_write_ms = monotonic_ms();
}

static void dispatch_ui_sync(const char *hw_id, int brightness, bool full_refresh);

static void *brightness_worker_proc(void *arg) {
    (void)arg;
    while (1) {
        pthread_mutex_lock(&g_cs);
        while (!g_workerStop && !g_workPending && !g_refreshRequested) {
            pthread_cond_wait(&g_workCond, &g_cs);
        }
        if (g_workerStop) {
            pthread_mutex_unlock(&g_cs);
            break;
        }
        bool do_refresh = g_refreshRequested;
        bool schedule_retry = g_refreshScheduleRetry;
        g_refreshRequested = false;
        g_refreshScheduleRetry = false;
        g_workPending = false;
        pthread_mutex_unlock(&g_cs);

        if (do_refresh) {
            bool any_fail = false;
            brightness_refresh_monitors_internal(&any_fail);
            dispatch_ui_sync(NULL, (schedule_retry && any_fail) ? 1 : 0, true);
        }

        for (int i = 0; i < MAX_APP_MONITORS; i++) {
            pthread_mutex_lock(&g_cs);
            if (g_workerStop) { pthread_mutex_unlock(&g_cs); break; }
            if (i >= g_monitorCount) { pthread_mutex_unlock(&g_cs); break; }

            MonitorInfo snap = g_monitors[i];
            if (snap.ddc.service != NULL) CFRetain(snap.ddc.service);
            long gen = g_monitorGeneration;
            uint64_t last_w = g_extra[i].last_write_ms;

            bool pending_bri = g_pendingWrite[i];
            int target_bri = g_targetBrightness[i];
            g_pendingWrite[i] = false;

            bool pending_con = g_extra[i].pending_contrast;
            bool con_is_set = g_extra[i].contrast_is_set;
            int con_val = g_extra[i].pending_contrast_val;
            bool has_con_cache = g_extra[i].has_contrast_cache;
            int con_cached = g_extra[i].cached_contrast;
            uint32_t con_max = g_extra[i].contrast_max;
            uint64_t con_last = g_extra[i].last_contrast_ms;
            g_extra[i].pending_contrast = false;

            bool pending_vol = g_extra[i].pending_volume;
            bool vol_is_set = g_extra[i].volume_is_set;
            int vol_val = g_extra[i].pending_volume_val;
            bool has_vol_cache = g_extra[i].has_volume_cache;
            int vol_cached = g_extra[i].cached_volume;
            uint32_t vol_max = g_extra[i].volume_max;
            uint64_t vol_last = g_extra[i].last_volume_ms;
            g_extra[i].pending_volume = false;

            bool pending_pwr = g_extra[i].pending_power;
            int pwr_act = g_extra[i].pending_power_action;
            int pwr_val = g_extra[i].pending_power_val;
            bool has_pwr_cache = g_extra[i].has_power_cache;
            int pwr_cached = g_extra[i].cached_power;
            g_extra[i].pending_power = false;

            bool pending_mute = g_extra[i].pending_mute;
            int mute_act = g_extra[i].pending_mute_action;
            int mute_val = g_extra[i].pending_mute_val;
            bool has_mute_cache = g_extra[i].has_mute_cache;
            int mute_cached = g_extra[i].cached_mute;
            g_extra[i].pending_mute = false;

            bool pending_inp = g_extra[i].pending_input;
            int inp_val = g_extra[i].pending_input_val;
            g_extra[i].pending_input = false;

            DdcContState rgb_snap[3];
            bool any_rgb = false;
            for (int ch = 0; ch < 3; ch++) {
                rgb_snap[ch] = g_extra[i].rgb[ch];
                if (rgb_snap[ch].pending) any_rgb = true;
                g_extra[i].rgb[ch].pending = false;
            }
            pthread_mutex_unlock(&g_cs);

            if (!pending_bri && !pending_con && !pending_vol && !pending_pwr && !pending_mute && !pending_inp && !any_rgb) {
                if (snap.ddc.service != NULL) CFRelease(snap.ddc.service);
                continue;
            }

            pthread_mutex_lock(&g_physLock);
            pthread_mutex_lock(&g_cs);
            bool valid_gen = (g_monitorGeneration == gen && i < g_monitorCount);
            pthread_mutex_unlock(&g_cs);

            if (valid_gen) {
                if (pending_bri) {
                    if (snap.uses_display_services || snap.is_internal) {
                        native_set_brightness_pct(snap.display_id, target_bri);
                        pthread_mutex_lock(&g_cs);
                        if (g_monitorGeneration == gen && i < g_monitorCount) {
                            g_extra[i].last_native_write_ms = monotonic_ms();
                        }
                        pthread_mutex_unlock(&g_cs);
                    } else if (snap.ddc.service != NULL) {
                        pace_monitor_bus(&last_w);
                        uint32_t raw_max = (snap.max_brightness > 0) ? (uint32_t)snap.max_brightness : 100U;
                        uint16_t raw = (uint16_t)ddc_scale_to_raw(target_bri, raw_max);
                        bool ok = ddc_write_vcp_raw_locked(i, &snap.ddc, &snap, gen, VCP_LUMINANCE, raw);
                        app_log("Worker: mon[%d] bri target=%d raw=%u ok=%d", i, target_bri, raw, ok);
                        if (!ok) {
                            bool notify = false;
                            pthread_mutex_lock(&g_cs);
                            if (g_monitorGeneration == gen && i < g_monitorCount && !g_monitors[i].ddc_unavailable) {
                                g_monitors[i].ddc_unavailable = true;
                                copy_str(g_monitors[i].ddc_error, sizeof(g_monitors[i].ddc_error),
                                         "DDC/CI write failed: monitor did not accept brightness command.");
                                notify = true;
                            }
                            pthread_mutex_unlock(&g_cs);
                            if (notify) {
                                dispatch_ui_sync(NULL, 0, true);
                            }
                        }
                    }
                }

                if (!snap.is_internal && !snap.uses_display_services && snap.ddc.service != NULL) {
                    if (pending_con) {
                        pace_monitor_bus(&last_w);
                        int nc = 0; uint32_t nmax = 100; bool upd = false;
                        process_ddc_continuous_locked(i, &snap.ddc, &snap, gen, VCP_CONTRAST, "Contrast",
                                                      has_con_cache, con_cached, con_max, con_last,
                                                      con_is_set, con_val, &nc, &nmax, &upd);
                        if (upd) {
                            pthread_mutex_lock(&g_cs);
                            if (g_monitorGeneration == gen && i < g_monitorCount) {
                                g_extra[i].has_contrast_cache = true;
                                g_extra[i].cached_contrast = nc;
                                g_extra[i].contrast_max = nmax;
                                g_extra[i].last_contrast_ms = monotonic_ms();
                                g_monitors[i].current_contrast = nc;
                            }
                            pthread_mutex_unlock(&g_cs);
                        }
                    }

                    if (pending_vol) {
                        pace_monitor_bus(&last_w);
                        int nv = 0; uint32_t nmax = 100; bool upd = false;
                        process_ddc_continuous_locked(i, &snap.ddc, &snap, gen, VCP_VOLUME, "Volume",
                                                      has_vol_cache, vol_cached, vol_max, vol_last,
                                                      vol_is_set, vol_val, &nv, &nmax, &upd);
                        if (upd) {
                            pthread_mutex_lock(&g_cs);
                            if (g_monitorGeneration == gen && i < g_monitorCount) {
                                g_extra[i].has_volume_cache = true;
                                g_extra[i].cached_volume = nv;
                                g_extra[i].volume_max = nmax;
                                g_extra[i].last_volume_ms = monotonic_ms();
                                g_monitors[i].current_volume = nv;
                            }
                            pthread_mutex_unlock(&g_cs);
                        }
                    }

                    if (pending_pwr) {
                        pace_monitor_bus(&last_w);
                        int mode = (pwr_val >= 1 && pwr_val <= 5) ? pwr_val : 4;
                        if (pwr_act == SHORTCUT_TOGGLE) {
                            int rcur = 0, rmax = 0;
                            bool unsup = false;
                            if (m1ddc_read_vcp_raw(snap.ddc, VCP_POWER_MODE, 2, &rcur, &rmax, &unsup)) {
                                mode = (rcur == 1) ? 4 : 1;
                            } else if (has_pwr_cache) {
                                mode = (pwr_cached == 1) ? 4 : 1;
                            } else {
                                mode = 4;
                            }
                        }
                        bool ok = ddc_write_vcp_raw_locked(i, &snap.ddc, &snap, gen, VCP_POWER_MODE, (uint16_t)mode);
                        if (ok) {
                            pthread_mutex_lock(&g_cs);
                            if (g_monitorGeneration == gen && i < g_monitorCount) {
                                g_extra[i].has_power_cache = true;
                                g_extra[i].cached_power = mode;
                            }
                            pthread_mutex_unlock(&g_cs);
                        }
                    }

                    if (pending_mute) {
                        pace_monitor_bus(&last_w);
                        int mval = (mute_val == 1 || mute_val == 2) ? mute_val : 1;
                        if (mute_act == SHORTCUT_TOGGLE) {
                            int rcur = 0, rmax = 0;
                            bool unsup = false;
                            if (m1ddc_read_vcp_raw(snap.ddc, VCP_MUTE, 2, &rcur, &rmax, &unsup)) {
                                mval = (rcur == 1) ? 2 : 1;
                            } else if (has_mute_cache) {
                                mval = (mute_cached == 1) ? 2 : 1;
                            } else {
                                mval = 1;
                            }
                        }
                        bool ok = ddc_write_vcp_raw_locked(i, &snap.ddc, &snap, gen, VCP_MUTE, (uint16_t)mval);
                        if (ok) {
                            pthread_mutex_lock(&g_cs);
                            if (g_monitorGeneration == gen && i < g_monitorCount) {
                                g_extra[i].has_mute_cache = true;
                                g_extra[i].cached_mute = mval;
                            }
                            pthread_mutex_unlock(&g_cs);
                        }
                    }

                    if (pending_inp) {
                        pace_monitor_bus(&last_w);
                        ddc_write_vcp_raw_locked(i, &snap.ddc, &snap, gen, VCP_INPUT, (uint16_t)inp_val);
                    }

                    static const uint8_t rgb_vcps[3] = { VCP_RED, VCP_GREEN, VCP_BLUE };
                    static const char *const rgb_labels[3] = { "Red Gain", "Green Gain", "Blue Gain" };
                    for (int ch = 0; ch < 3; ch++) {
                        if (!rgb_snap[ch].pending) continue;
                        pace_monitor_bus(&last_w);
                        int nv = 0; uint32_t nmax = 100; bool upd = false;
                        process_ddc_continuous_locked(i, &snap.ddc, &snap, gen, rgb_vcps[ch], rgb_labels[ch],
                                                      rgb_snap[ch].has_cache, rgb_snap[ch].cached_val,
                                                      rgb_snap[ch].max_val, rgb_snap[ch].last_ms,
                                                      rgb_snap[ch].is_set, rgb_snap[ch].pending_val,
                                                      &nv, &nmax, &upd);
                        if (upd) {
                            pthread_mutex_lock(&g_cs);
                            if (g_monitorGeneration == gen && i < g_monitorCount) {
                                g_extra[i].rgb[ch].has_cache = true;
                                g_extra[i].rgb[ch].cached_val = nv;
                                g_extra[i].rgb[ch].max_val = nmax;
                                g_extra[i].rgb[ch].last_ms = monotonic_ms();
                                if (ch == 0) g_monitors[i].current_red = nv;
                                else if (ch == 1) g_monitors[i].current_green = nv;
                                else g_monitors[i].current_blue = nv;
                            }
                            pthread_mutex_unlock(&g_cs);
                        }
                    }
                }

                pthread_mutex_lock(&g_cs);
                if (g_monitorGeneration == gen && i < g_monitorCount) {
                    g_extra[i].last_write_ms = last_w;
                }
                pthread_mutex_unlock(&g_cs);
            }
            pthread_mutex_unlock(&g_physLock);
            if (snap.ddc.service != NULL) CFRelease(snap.ddc.service);
        }
    }
    return NULL;
}

#ifndef M1DDC_GUI_TEST
static void brightness_init(AppSettings *settings) {
    g_settings = settings;
    if (settings) {
        int ms = settings->ddc_read_wait_ms;
        if (ms < 1) ms = 1;
        if (ms > DDC_READ_WAIT_MAX_MS) ms = DDC_READ_WAIT_MAX_MS;
        ddcReadWait = (useconds_t)(ms * 1000);
    }
    bool any_fail = false;
    brightness_refresh_monitors_internal(&any_fail);
    (void)any_fail;

    pthread_mutex_lock(&g_cs);
    g_workerStop = false;
    g_workPending = false;
    g_refreshRequested = false;
    g_refreshScheduleRetry = false;
    g_refreshScheduleRetry = false;
    pthread_mutex_unlock(&g_cs);
    if (pthread_create(&g_workerThread, NULL, brightness_worker_proc, NULL) == 0) {
        g_workerRunning = true;
    }
}
#endif

static void brightness_cleanup(void) {
    if (g_workerRunning) {
        pthread_mutex_lock(&g_cs);
        g_workerStop = true;
        pthread_cond_signal(&g_workCond);
        pthread_mutex_unlock(&g_cs);
        pthread_join(g_workerThread, NULL);
        g_workerRunning = false;
    }
#ifndef M1DDC_GUI_TEST
    unregister_all_builtin_brightness_notifications();
#endif
    pthread_mutex_lock(&g_physLock);
    pthread_mutex_lock(&g_cs);
    release_monitor_transports(g_monitors, g_monitorCount);
    g_monitorCount = 0;
    pthread_mutex_unlock(&g_cs);
    pthread_mutex_unlock(&g_physLock);
}

#ifndef M1DDC_GUI_TEST
static void brightness_request_refresh_with_retry(bool schedule_retry_on_fail) {
    pthread_mutex_lock(&g_cs);
    g_refreshRequested = true;
    if (schedule_retry_on_fail) g_refreshScheduleRetry = true;
    pthread_cond_signal(&g_workCond);
    pthread_mutex_unlock(&g_cs);
}

static void brightness_request_refresh(void) {
    brightness_request_refresh_with_retry(false);
}
#endif

static void queue_extra_continuous(bool *pending, bool *is_set, int *pending_val, int action, int value) {
    if (action == SHORTCUT_SET_TO) {
        int clamped = value;
        if (clamped < 0) clamped = 0;
        if (clamped > 100) clamped = 100;
        *is_set = true;
        *pending_val = clamped;
        *pending = true;
    } else {
        int delta = (action == SHORTCUT_DECREASE) ? -value : value;
        if (*pending) {
            *pending_val += delta;
            if (*is_set) {
                if (*pending_val < 0) *pending_val = 0;
                if (*pending_val > 100) *pending_val = 100;
            }
        } else {
            *is_set = false;
            *pending_val = delta;
            *pending = true;
        }
    }
}

static bool monitor_matches_target(const MonitorInfo *m, const char *target_id) {
    if (!target_id || !*target_id || strcasecmp(target_id, "ALL") == 0) return true;
    if (strcasecmp(m->hardware_id, target_id) == 0) return true;
    if (m->legacy_id[0] && strcasecmp(m->legacy_id, target_id) == 0) return true;
    if (m->cg_uuid[0] && strcasecmp(m->cg_uuid, target_id) == 0) return true;
    return false;
}

static void update_known_last_brightness(const char *hardware_id, int brightness) {
    if (!g_settings || !hardware_id || !*hardware_id) return;
    settings_lock();
    for (int k = 0; k < g_settings->known_monitor_count; k++) {
        if (strcasecmp(g_settings->known_monitors[k].hardware_id, hardware_id) == 0) {
            g_settings->known_monitors[k].last_brightness = brightness;
            break;
        }
    }
    settings_unlock();
}

static int brightness_get_native_display_ids(CGDirectDisplayID *out_ids, int cap) {
    if (!out_ids || cap <= 0) return 0;
    int count = 0;
    pthread_mutex_lock(&g_cs);
    for (int i = 0; i < g_monitorCount && count < cap; i++) {
        if ((g_monitors[i].is_internal || g_monitors[i].uses_display_services) &&
            g_monitors[i].display_id != 0) {
            CGDirectDisplayID did = g_monitors[i].display_id;
            bool dup = false;
            for (int j = 0; j < count; j++) {
                if (out_ids[j] == did) { dup = true; break; }
            }
            if (!dup) out_ids[count++] = did;
        }
    }
    pthread_mutex_unlock(&g_cs);
    return count;
}

static bool brightness_apply_native_push(CGDirectDisplayID did, int pct, uint64_t now_ms,
                                         char *out_hw_id, size_t hw_cap) {
    if (out_hw_id && hw_cap > 0) out_hw_id[0] = '\0';
    if (did == 0) return false;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    char matched[128] = "";
    pthread_mutex_lock(&g_cs);
    for (int i = 0; i < g_monitorCount; i++) {
        if (!(g_monitors[i].is_internal || g_monitors[i].uses_display_services)) continue;
        if (g_monitors[i].display_id != did) continue;
        if (g_pendingWrite[i]) continue;
        int cur = g_monitors[i].current_brightness;
        if (cur == pct) continue;
        /* Ignore +/-1% float quantization settle bounces immediately after our own native write. */
        if (abs(pct - cur) <= 1 && g_extra[i].last_native_write_ms != 0 &&
            now_ms >= g_extra[i].last_native_write_ms &&
            (now_ms - g_extra[i].last_native_write_ms) < 150ULL) {
            continue;
        }
        g_monitors[i].current_brightness = pct;
        g_monitors[i].has_ddc_read = true;
        g_targetBrightness[i] = pct;
        copy_str(matched, sizeof(matched), g_monitors[i].hardware_id);
        break;
    }
    pthread_mutex_unlock(&g_cs);

    if (!matched[0]) return false;
    update_known_last_brightness(matched, pct);
    if (out_hw_id && hw_cap > 0) copy_str(out_hw_id, hw_cap, matched);
    return true;
}

static bool brightness_set_by_hardware_id(const char *hardware_id, int brightness) {
    if (!hardware_id || !*hardware_id) return false;
    if (brightness < 0) brightness = 0;
    if (brightness > 100) brightness = 100;

    char matched[128] = "";
    pthread_mutex_lock(&g_cs);
    for (int i = 0; i < g_monitorCount; i++) {
        if (monitor_matches_target(&g_monitors[i], hardware_id)) {
            if (g_monitors[i].ddc_unavailable) {
                break;
            }
            g_monitors[i].current_brightness = brightness;
            g_targetBrightness[i] = brightness;
            g_pendingWrite[i] = true;
            if (g_monitors[i].is_internal || g_monitors[i].uses_display_services) {
                g_extra[i].last_native_write_ms = monotonic_ms();
            }
            g_workPending = true;
            copy_str(matched, sizeof(matched), g_monitors[i].hardware_id);
            pthread_cond_signal(&g_workCond);
            break;
        }
    }
    pthread_mutex_unlock(&g_cs);

    if (matched[0]) {
        update_known_last_brightness(matched, brightness);
        dispatch_ui_sync(matched, brightness, false);
        return true;
    }
    return false;
}

static void brightness_adjust_feature(const char *target_id, int feature, int action, int value) {
    typedef struct { char hw_id[128]; int val; } AdjEv;
    AdjEv updated[MAX_APP_MONITORS];
    int upd_cnt = 0;
    bool queued_any = false;

    pthread_mutex_lock(&g_cs);
    for (int i = 0; i < g_monitorCount; i++) {
        if (!monitor_matches_target(&g_monitors[i], target_id)) continue;
        if (g_monitors[i].ddc_unavailable && !g_monitors[i].is_internal && !g_monitors[i].uses_display_services) continue;

        if (feature == DDC_FEATURE_BRIGHTNESS) {
            int cur = g_monitors[i].current_brightness;
            int next = ddc_compute_next_value(cur, action, value, 0, 100);
            g_monitors[i].current_brightness = next;
            g_targetBrightness[i] = next;
            g_pendingWrite[i] = true;
            if (g_monitors[i].is_internal || g_monitors[i].uses_display_services) {
                g_extra[i].last_native_write_ms = monotonic_ms();
            }
            copy_str(updated[upd_cnt].hw_id, sizeof(updated[upd_cnt].hw_id), g_monitors[i].hardware_id);
            updated[upd_cnt].val = next;
            upd_cnt++;
            queued_any = true;
        } else if (!g_monitors[i].is_internal && !g_monitors[i].uses_display_services &&
                   g_monitors[i].ddc.service != NULL) {
            if (feature == DDC_FEATURE_CONTRAST) {
                queue_extra_continuous(&g_extra[i].pending_contrast,
                                       &g_extra[i].contrast_is_set,
                                       &g_extra[i].pending_contrast_val,
                                       action, value);
                queued_any = true;
            } else if (feature == DDC_FEATURE_VOLUME) {
                queue_extra_continuous(&g_extra[i].pending_volume,
                                       &g_extra[i].volume_is_set,
                                       &g_extra[i].pending_volume_val,
                                       action, value);
                queued_any = true;
            } else if (feature == DDC_FEATURE_POWER_MODE) {
                g_extra[i].pending_power = true;
                g_extra[i].pending_power_action = action;
                g_extra[i].pending_power_val = (value >= 1 && value <= 5) ? value : 4;
                queued_any = true;
            } else if (feature == DDC_FEATURE_MUTE) {
                g_extra[i].pending_mute = true;
                g_extra[i].pending_mute_action = action;
                g_extra[i].pending_mute_val = (value == 2) ? 2 : 1;
                queued_any = true;
            } else if (feature == DDC_FEATURE_INPUT) {
                g_extra[i].pending_input = true;
                g_extra[i].pending_input_val = value;
                queued_any = true;
            } else if (feature >= DDC_FEATURE_RED && feature <= DDC_FEATURE_BLUE) {
                int ch = feature - DDC_FEATURE_RED;
                queue_extra_continuous(&g_extra[i].rgb[ch].pending,
                                       &g_extra[i].rgb[ch].is_set,
                                       &g_extra[i].rgb[ch].pending_val,
                                       action, value);
                queued_any = true;
            }
        }
    }
    if (queued_any) {
        g_workPending = true;
        pthread_cond_signal(&g_workCond);
    }
    pthread_mutex_unlock(&g_cs);

    for (int u = 0; u < upd_cnt; u++) {
        update_known_last_brightness(updated[u].hw_id, updated[u].val);
        dispatch_ui_sync(updated[u].hw_id, updated[u].val, false);
    }
}

static bool brightness_set_extra_slider(const char *hardware_id, int feature, int value) {
    if (!hardware_id || !*hardware_id) return false;
    if (feature == DDC_FEATURE_BRIGHTNESS) {
        return brightness_set_by_hardware_id(hardware_id, value);
    }
    if (feature == DDC_FEATURE_GAMMA_DIM) {
        if (value < 10) value = 10;
        if (value > 100) value = 100;
        char matched[128] = "";
        pthread_mutex_lock(&g_cs);
        for (int i = 0; i < g_monitorCount; i++) {
            if (monitor_matches_target(&g_monitors[i], hardware_id)) {
                g_monitors[i].gamma_dim_pct = value;
                copy_str(matched, sizeof(matched), g_monitors[i].hardware_id);
                break;
            }
        }
        pthread_mutex_unlock(&g_cs);
        if (!matched[0]) return false;
        if (g_settings) {
            settings_lock();
            for (int k = 0; k < g_settings->known_monitor_count; k++) {
                if (strcasecmp(g_settings->known_monitors[k].hardware_id, matched) == 0) {
                    g_settings->known_monitors[k].gamma_dim_pct = value;
                    break;
                }
            }
            settings_unlock();
        }
        gamma_reapply_all_monitors();
        return true;
    }

    if (value < 0) value = 0;
    if (value > 100) value = 100;
    bool ok = false;
    pthread_mutex_lock(&g_cs);
    for (int i = 0; i < g_monitorCount; i++) {
        if (!monitor_matches_target(&g_monitors[i], hardware_id)) continue;
        if (g_monitors[i].is_internal || g_monitors[i].uses_display_services ||
            g_monitors[i].ddc.service == NULL || g_monitors[i].ddc_unavailable) {
            break;
        }
        if (feature == DDC_FEATURE_CONTRAST) {
            g_monitors[i].current_contrast = value;
            queue_extra_continuous(&g_extra[i].pending_contrast, &g_extra[i].contrast_is_set,
                                   &g_extra[i].pending_contrast_val, SHORTCUT_SET_TO, value);
            ok = true;
        } else if (feature == DDC_FEATURE_VOLUME) {
            g_monitors[i].current_volume = value;
            queue_extra_continuous(&g_extra[i].pending_volume, &g_extra[i].volume_is_set,
                                   &g_extra[i].pending_volume_val, SHORTCUT_SET_TO, value);
            ok = true;
        } else if (feature >= DDC_FEATURE_RED && feature <= DDC_FEATURE_BLUE) {
            int ch = feature - DDC_FEATURE_RED;
            if (ch == 0) g_monitors[i].current_red = value;
            else if (ch == 1) g_monitors[i].current_green = value;
            else g_monitors[i].current_blue = value;
            queue_extra_continuous(&g_extra[i].rgb[ch].pending, &g_extra[i].rgb[ch].is_set,
                                   &g_extra[i].rgb[ch].pending_val, SHORTCUT_SET_TO, value);
            ok = true;
        }
        if (ok) {
            g_workPending = true;
            pthread_cond_signal(&g_workCond);
        }
        break;
    }
    pthread_mutex_unlock(&g_cs);
    return ok;
}

#ifdef M1DDC_GUI_TEST
static bool brightness_set_monitor_sliders_mask(const char *hardware_id, uint32_t mask) {
    if (!hardware_id || !*hardware_id || !g_settings) return false;
    mask &= 0x7FU;
    bool changed = false;
    settings_lock();
    for (int k = 0; k < g_settings->known_monitor_count; k++) {
        KnownMonitorEntry *km = &g_settings->known_monitors[k];
        if (strcasecmp(km->hardware_id, hardware_id) == 0) {
            if (km->is_internal) mask &= (SLIDER_BRIGHTNESS | SLIDER_GAMMA_DIM);
            if (km->enabled_sliders != mask) {
                km->enabled_sliders = mask;
                changed = true;
            }
            break;
        }
    }
    settings_unlock();

    pthread_mutex_lock(&g_cs);
    for (int i = 0; i < g_monitorCount; i++) {
        if (strcasecmp(g_monitors[i].hardware_id, hardware_id) == 0) {
            if (g_monitors[i].is_internal || g_monitors[i].uses_display_services) {
                mask &= (SLIDER_BRIGHTNESS | SLIDER_GAMMA_DIM);
            }
            g_monitors[i].enabled_sliders = mask;
            break;
        }
    }
    pthread_mutex_unlock(&g_cs);

    if (changed) settings_save_locked(g_settings);
    return changed;
}
#endif

static bool brightness_set_monitor_gamma(const char *target_id, int filter_mode, int dim_pct) {
    if (!target_id || !*target_id) return false;
    if (g_settings && !gamma_mode_is_valid(filter_mode, g_settings)) filter_mode = GAMMA_FILTER_NONE;

    char matched_ids[MAX_APP_MONITORS][128];
    int mcnt = 0;
    pthread_mutex_lock(&g_cs);
    for (int i = 0; i < g_monitorCount; i++) {
        if (monitor_matches_target(&g_monitors[i], target_id)) {
            g_monitors[i].gamma_filter = filter_mode;
            if (dim_pct >= 10 && dim_pct <= 100) g_monitors[i].gamma_dim_pct = dim_pct;
            copy_str(matched_ids[mcnt++], 128, g_monitors[i].hardware_id);
        }
    }
    pthread_mutex_unlock(&g_cs);

    if (g_settings) {
        settings_lock();
        if (filter_mode != GAMMA_FILTER_NONE) {
            g_settings->last_gamma_filter = filter_mode;
        }
        for (int k = 0; k < g_settings->known_monitor_count; k++) {
            KnownMonitorEntry *km = &g_settings->known_monitors[k];
            bool hit = (strcasecmp(target_id, "ALL") == 0);
            for (int m = 0; !hit && m < mcnt; m++) {
                if (strcasecmp(km->hardware_id, matched_ids[m]) == 0) hit = true;
            }
            if (hit) {
                km->gamma_filter = filter_mode;
                if (dim_pct >= 10 && dim_pct <= 100) km->gamma_dim_pct = dim_pct;
            }
        }
        settings_unlock();
        settings_save_locked(g_settings);
    }

    gamma_reapply_all_monitors();
    return mcnt > 0;
}

static void brightness_apply_rule_values(const char *target_id, int bri, int con, int vol,
                                         int r, int g, int b, int gamma_filter) {
    if (!target_id || !*target_id) target_id = "ALL";
    if (bri >= 0) brightness_adjust_feature(target_id, DDC_FEATURE_BRIGHTNESS, SHORTCUT_SET_TO, bri);
    if (con >= 0) brightness_adjust_feature(target_id, DDC_FEATURE_CONTRAST, SHORTCUT_SET_TO, con);
    if (vol >= 0) brightness_adjust_feature(target_id, DDC_FEATURE_VOLUME, SHORTCUT_SET_TO, vol);
    if (r >= 0)   brightness_adjust_feature(target_id, DDC_FEATURE_RED, SHORTCUT_SET_TO, r);
    if (g >= 0)   brightness_adjust_feature(target_id, DDC_FEATURE_GREEN, SHORTCUT_SET_TO, g);
    if (b >= 0)   brightness_adjust_feature(target_id, DDC_FEATURE_BLUE, SHORTCUT_SET_TO, b);
    if (gamma_filter >= 0 && (!g_settings || gamma_mode_is_valid(gamma_filter, g_settings))) {
        brightness_set_monitor_gamma(target_id, gamma_filter, -1);
    }
}

static bool app_preset_on_app_activated(const char *bundle_id) {
    if (!g_settings || !bundle_id || !*bundle_id) return false;
    AppPresetRule matched[MAX_APP_PRESETS];
    int mcnt = 0;
    bool any_disable_ns = false;

    settings_lock();
    for (int i = 0; i < g_settings->trigger_count && mcnt < MAX_APP_PRESETS; i++) {
        const PresetTrigger *t = &g_settings->triggers[i];
        if (!t->enabled || t->type != 0 || !t->bundle_id[0] || !t->preset_id[0]) continue;
        if (strcasecmp(t->bundle_id, bundle_id) == 0) {
            for (int p = 0; p < g_settings->app_preset_count; p++) {
                if (g_settings->app_presets[p].enabled && strcmp(g_settings->app_presets[p].id, t->preset_id) == 0) {
                    matched[mcnt++] = g_settings->app_presets[p];
                    if (g_settings->app_presets[p].disable_night_shift) any_disable_ns = true;
                    break;
                }
            }
        }
    }
    for (int i = 0; i < g_settings->app_preset_count && mcnt < MAX_APP_PRESETS; i++) {
        const AppPresetRule *p = &g_settings->app_presets[i];
        if (!p->enabled || !p->bundle_id[0]) continue;
        if (strcasecmp(p->bundle_id, bundle_id) == 0) {
            matched[mcnt++] = *p;
            if (p->disable_night_shift) any_disable_ns = true;
        }
    }
    settings_unlock();

    for (int i = 0; i < mcnt; i++) {
        const AppPresetRule *p = &matched[i];
        brightness_apply_rule_values(p->target_monitor_id, p->brightness, p->contrast,
                                     p->volume, p->red, p->green, p->blue, p->gamma_filter);
    }
#ifndef M1DDC_GUI_TEST
    nightshift_set_override(any_disable_ns);
#else
    (void)any_disable_ns;
#endif
    return mcnt > 0;
}

static int schedule_compute_next_delay_sec(const AppSettings *s, time_t now,
                                           int *out_indices, int max_out, int *out_count) {
    if (out_count) *out_count = 0;
    if (!s || (s->schedule_count <= 0 && s->trigger_count <= 0)) return -1;

    struct tm lt;
    localtime_r(&now, &lt);
    int cur_dow = lt.tm_wday; /* 0=Sun..6=Sat */
    int cur_sec = lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;

    int best_delta = -1;
    int cnt = 0;
    for (int i = 0; i < s->schedule_count; i++) {
        const DdcScheduleRule *sc = &s->schedules[i];
        if (!sc->enabled) continue;
        uint8_t dmask = sc->days_mask ? sc->days_mask : 0x7F;
        int tgt_sec = sc->hour * 3600 + sc->minute * 60;

        int rule_delta = -1;
        for (int off = 0; off < 8; off++) {
            int dow = (cur_dow + off) % 7;
            if (!(dmask & (1U << dow))) continue;
            int d = off * 86400 + (tgt_sec - cur_sec);
            if (d > 0) { rule_delta = d; break; }
        }
        if (rule_delta <= 0) continue;

        if (best_delta < 0 || rule_delta < best_delta) {
            best_delta = rule_delta;
            cnt = 0;
            if (out_indices && cnt < max_out) out_indices[cnt++] = i;
        } else if (rule_delta == best_delta) {
            if (out_indices && cnt < max_out) out_indices[cnt++] = i;
        }
    }
    for (int i = 0; i < s->trigger_count; i++) {
        const PresetTrigger *t = &s->triggers[i];
        if (!t->enabled || t->type != 1 || !t->preset_id[0]) continue;
        uint8_t dmask = t->days_mask ? t->days_mask : 0x7F;
        int tgt_sec = t->hour * 3600 + t->minute * 60;
        int rule_delta = -1;
        for (int off = 0; off < 8; off++) {
            int dow = (cur_dow + off) % 7;
            if (!(dmask & (1U << dow))) continue;
            int d = off * 86400 + (tgt_sec - cur_sec);
            if (d > 0) { rule_delta = d; break; }
        }
        if (rule_delta <= 0) continue;
        if (best_delta < 0 || rule_delta < best_delta) {
            best_delta = rule_delta;
            cnt = 0;
            if (out_indices && cnt < max_out) out_indices[cnt++] = 1000 + i;
        } else if (rule_delta == best_delta) {
            if (out_indices && cnt < max_out) out_indices[cnt++] = 1000 + i;
        }
    }
    if (out_count) *out_count = cnt;
    return best_delta;
}

#ifndef M1DDC_GUI_TEST
static dispatch_source_t g_schedTimer = NULL;
static void schedule_rearm_timer(void);

static void schedule_fire_cb(void *ctx) {
    (void)ctx;
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    int cur_dow = lt.tm_wday;

    DdcScheduleRule to_run[MAX_SCHEDULE_RULES];
    int rcnt = 0;
    AppPresetRule trig_presets[MAX_PRESET_TRIGGERS];
    int tpcnt = 0;
    settings_lock();
    if (g_settings) {
        for (int i = 0; i < g_settings->schedule_count && rcnt < MAX_SCHEDULE_RULES; i++) {
            const DdcScheduleRule *sc = &g_settings->schedules[i];
            if (!sc->enabled) continue;
            uint8_t dmask = sc->days_mask ? sc->days_mask : 0x7F;
            if (!(dmask & (1U << cur_dow))) continue;
            if (sc->hour == lt.tm_hour && sc->minute == lt.tm_min) {
                to_run[rcnt++] = *sc;
            }
        }
        for (int i = 0; i < g_settings->trigger_count && tpcnt < MAX_PRESET_TRIGGERS; i++) {
            const PresetTrigger *t = &g_settings->triggers[i];
            if (!t->enabled || t->type != 1 || !t->preset_id[0]) continue;
            uint8_t dmask = t->days_mask ? t->days_mask : 0x7F;
            if (!(dmask & (1U << cur_dow))) continue;
            if (t->hour == lt.tm_hour && t->minute == lt.tm_min) {
                for (int p = 0; p < g_settings->app_preset_count; p++) {
                    if (g_settings->app_presets[p].enabled && strcmp(g_settings->app_presets[p].id, t->preset_id) == 0) {
                        trig_presets[tpcnt++] = g_settings->app_presets[p];
                        break;
                    }
                }
            }
        }
    }
    settings_unlock();

    for (int i = 0; i < tpcnt; i++) {
        brightness_apply_rule_values(trig_presets[i].target_monitor_id, trig_presets[i].brightness,
                                     trig_presets[i].contrast, trig_presets[i].volume,
                                     trig_presets[i].red, trig_presets[i].green, trig_presets[i].blue,
                                     trig_presets[i].gamma_filter);
        nightshift_set_override(trig_presets[i].disable_night_shift);
    }

    for (int i = 0; i < rcnt; i++) {
        if (to_run[i].preset_id[0]) {
            AppPresetRule pr;
            bool found = false;
            settings_lock();
            if (g_settings) {
                for (int p = 0; p < g_settings->app_preset_count; p++) {
                    if (strcmp(g_settings->app_presets[p].id, to_run[i].preset_id) == 0) {
                        pr = g_settings->app_presets[p];
                        found = true;
                        break;
                    }
                }
            }
            settings_unlock();
            if (found) {
                brightness_apply_rule_values(pr.target_monitor_id, pr.brightness, pr.contrast,
                                             pr.volume, pr.red, pr.green, pr.blue, pr.gamma_filter);
                nightshift_set_override(pr.disable_night_shift);
                continue;
            }
        }
        brightness_apply_rule_values(to_run[i].target_monitor_id,
                                     to_run[i].brightness, to_run[i].contrast,
                                     -1, -1, -1, -1, to_run[i].gamma_filter);
    }
    schedule_rearm_timer();
}

static void schedule_rearm_timer(void) {
    if (g_schedTimer) {
        dispatch_source_cancel(g_schedTimer);
        dispatch_release(g_schedTimer);
        g_schedTimer = NULL;
    }
    settings_lock();
    int delay = g_settings ? schedule_compute_next_delay_sec(g_settings, time(NULL), NULL, 0, NULL) : -1;
    settings_unlock();
    if (delay <= 0) return;

    g_schedTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    if (!g_schedTimer) return;
    dispatch_source_set_timer(g_schedTimer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay * NSEC_PER_SEC),
                              DISPATCH_TIME_FOREVER, 2ULL * NSEC_PER_SEC);
    dispatch_source_set_event_handler_f(g_schedTimer, schedule_fire_cb);
    dispatch_resume(g_schedTimer);
}
#endif

#ifndef M1DDC_GUI_TEST
static CGDirectDisplayID g_dsRegIds[MAX_APP_MONITORS];
static int g_dsRegCount = 0;

static bool contains_display_id(const CGDirectDisplayID *ids, int count, CGDirectDisplayID target) {
    for (int i = 0; i < count; i++) {
        if (ids[i] == target) return true;
    }
    return false;
}

static void main_ds_sync_cb(void *ctx) {
    CGDirectDisplayID did = (CGDirectDisplayID)(uintptr_t)ctx;
    int pct = 0;
    if (!native_get_brightness_pct(did, &pct)) return;
    char hw_id[128] = "";
    if (brightness_apply_native_push(did, pct, monotonic_ms(), hw_id, sizeof(hw_id)) && hw_id[0]) {
        dispatch_ui_sync(hw_id, pct, false);
    }
}

static void on_ds_brightness_changed(void *center, void *observer, CFStringRef name,
                                     const void *object, CFDictionaryRef user_info) {
    (void)center; (void)name; (void)object; (void)user_info;
    CGDirectDisplayID did = (CGDirectDisplayID)(uintptr_t)observer;
    if (did == 0) return;
    dispatch_async_f(dispatch_get_main_queue(), (void *)(uintptr_t)did, main_ds_sync_cb);
}

static int brightness_sync_native_monitors_now(bool dispatch_ui) {
    CGDirectDisplayID ids[MAX_APP_MONITORS];
    int count = brightness_get_native_display_ids(ids, MAX_APP_MONITORS);
    int updated = 0;
    uint64_t now = monotonic_ms();
    for (int i = 0; i < count; i++) {
        int pct = 0;
        if (!native_get_brightness_pct(ids[i], &pct)) continue;
        char hw_id[128] = "";
        if (brightness_apply_native_push(ids[i], pct, now, hw_id, sizeof(hw_id))) {
            updated++;
            if (dispatch_ui && hw_id[0]) {
                dispatch_ui_sync(hw_id, pct, false);
            }
        }
    }
    return updated;
}

static void unregister_all_builtin_brightness_notifications(void) {
    pthread_once(&g_dsOnce, init_display_services);
    if (g_dsUnreg) {
        for (int i = 0; i < g_dsRegCount; i++) {
            g_dsUnreg(g_dsRegIds[i], (void *)(uintptr_t)g_dsRegIds[i]);
        }
    }
    g_dsRegCount = 0;
}

static void sync_builtin_brightness_notifications(void) {
    pthread_once(&g_dsOnce, init_display_services);
    if (!g_dsReg || !g_dsUnreg) return;

    CGDirectDisplayID desired[MAX_APP_MONITORS];
    int desired_count = brightness_get_native_display_ids(desired, MAX_APP_MONITORS);

    int kept = 0;
    for (int i = 0; i < g_dsRegCount; i++) {
        if (contains_display_id(desired, desired_count, g_dsRegIds[i])) {
            g_dsRegIds[kept++] = g_dsRegIds[i];
        } else {
            g_dsUnreg(g_dsRegIds[i], (void *)(uintptr_t)g_dsRegIds[i]);
            app_log("DisplayServices: unregistered brightness listener for ID %u", g_dsRegIds[i]);
        }
    }
    g_dsRegCount = kept;

    bool added = false;
    for (int i = 0; i < desired_count && g_dsRegCount < MAX_APP_MONITORS; i++) {
        if (!contains_display_id(g_dsRegIds, g_dsRegCount, desired[i])) {
            int rc = g_dsReg(desired[i], (void *)(uintptr_t)desired[i], on_ds_brightness_changed);
            if (rc == 0) {
                g_dsRegIds[g_dsRegCount++] = desired[i];
                added = true;
                app_log("DisplayServices: registered brightness listener for ID %u", desired[i]);
            } else {
                app_log("DisplayServices: failed to register brightness listener for ID %u (rc=%d)", desired[i], rc);
            }
        }
    }
    if (added) {
        brightness_sync_native_monitors_now(true);
    }
}

static void main_sync_ds_notifications_cb(void *ctx) {
    (void)ctx;
    sync_builtin_brightness_notifications();
}
#endif

static int compare_known_views(const void *a, const void *b) {
    const KnownMonitorView *va = (const KnownMonitorView *)a;
    const KnownMonitorView *vb = (const KnownMonitorView *)b;
    if (va->is_connected != vb->is_connected) return vb->is_connected ? 1 : -1;
    return strcmp(vb->last_seen, va->last_seen);
}

static int brightness_get_known_monitors(KnownMonitorView *out_list, int max_count) {
    if (!out_list || max_count <= 0) return 0;

    MonitorInfo live[MAX_APP_MONITORS];
    int live_count = 0;
    pthread_mutex_lock(&g_cs);
    live_count = g_monitorCount;
    if (live_count > MAX_APP_MONITORS) live_count = MAX_APP_MONITORS;
    for (int i = 0; i < live_count; i++) live[i] = g_monitors[i];
    pthread_mutex_unlock(&g_cs);

    int out_count = 0;
    if (g_settings) {
        settings_lock();
        for (int k = 0; k < g_settings->known_monitor_count && out_count < max_count; k++) {
            const KnownMonitorEntry *km = &g_settings->known_monitors[k];
            KnownMonitorView *v = &out_list[out_count];
            memset(v, 0, sizeof(*v));
            copy_str(v->hardware_id, sizeof(v->hardware_id), km->hardware_id);
            copy_str(v->legacy_id, sizeof(v->legacy_id), km->legacy_id);
            copy_str(v->device_name, sizeof(v->device_name), km->device_name);
            copy_str(v->system_model_name, sizeof(v->system_model_name), km->system_model_name);
            copy_str(v->nickname, sizeof(v->nickname), km->nickname);
            v->is_internal = km->is_internal;
            copy_str(v->last_seen, sizeof(v->last_seen), km->last_seen);
            v->current_brightness = km->last_brightness;
            v->enabled_sliders = km->enabled_sliders ? km->enabled_sliders : SLIDER_BRIGHTNESS;
            v->gamma_filter = km->gamma_filter;
            v->gamma_dim_pct = (km->gamma_dim_pct >= 10 && km->gamma_dim_pct <= 100) ? km->gamma_dim_pct : 100;

            for (int m = 0; m < live_count; m++) {
                if (strcasecmp(live[m].hardware_id, km->hardware_id) == 0 ||
                    (live[m].legacy_id[0] && strcasecmp(live[m].legacy_id, km->hardware_id) == 0)) {
                    v->is_connected = true;
                    v->uses_display_services = live[m].uses_display_services;
                    v->is_inactive_input = live[m].is_inactive_input;
                    v->ddc_unavailable = live[m].ddc_unavailable;
                    copy_str(v->ddc_error, sizeof(v->ddc_error), live[m].ddc_error);
                    v->current_brightness = live[m].current_brightness;
                    v->enabled_sliders = live[m].enabled_sliders;
                    v->extra_unavail_mask = live[m].extra_unavail_mask;
                    v->current_contrast = live[m].current_contrast;
                    v->current_volume = live[m].current_volume;
                    v->current_red = live[m].current_red;
                    v->current_green = live[m].current_green;
                    v->current_blue = live[m].current_blue;
                    v->gamma_filter = live[m].gamma_filter;
                    v->gamma_dim_pct = live[m].gamma_dim_pct;
                    break;
                }
            }
            copy_str(v->display_name, sizeof(v->display_name),
                     v->nickname[0] ? v->nickname : v->system_model_name);
            out_count++;
        }
        settings_unlock();
    }

    for (int m = 0; m < live_count && out_count < max_count; m++) {
        bool already = false;
        for (int o = 0; o < out_count; o++) {
            if (strcasecmp(out_list[o].hardware_id, live[m].hardware_id) == 0) {
                already = true;
                break;
            }
        }
        if (!already) {
            KnownMonitorView *v = &out_list[out_count++];
            memset(v, 0, sizeof(*v));
            copy_str(v->hardware_id, sizeof(v->hardware_id), live[m].hardware_id);
            copy_str(v->legacy_id, sizeof(v->legacy_id), live[m].legacy_id);
            copy_str(v->device_name, sizeof(v->device_name), live[m].device_name);
            copy_str(v->system_model_name, sizeof(v->system_model_name), live[m].model_name);
            copy_str(v->nickname, sizeof(v->nickname), live[m].nickname);
            copy_str(v->display_name, sizeof(v->display_name), live[m].display_name);
            v->is_internal = live[m].is_internal;
            v->uses_display_services = live[m].uses_display_services;
            v->is_connected = true;
            v->is_inactive_input = live[m].is_inactive_input;
            v->ddc_unavailable = live[m].ddc_unavailable;
            copy_str(v->ddc_error, sizeof(v->ddc_error), live[m].ddc_error);
            v->current_brightness = live[m].current_brightness;
            v->enabled_sliders = live[m].enabled_sliders;
            v->extra_unavail_mask = live[m].extra_unavail_mask;
            v->current_contrast = live[m].current_contrast;
            v->current_volume = live[m].current_volume;
            v->current_red = live[m].current_red;
            v->current_green = live[m].current_green;
            v->current_blue = live[m].current_blue;
            v->gamma_filter = live[m].gamma_filter;
            v->gamma_dim_pct = live[m].gamma_dim_pct;
        }
    }

    if (out_count > 1) {
        qsort(out_list, (size_t)out_count, sizeof(KnownMonitorView), compare_known_views);
    }
    return out_count;
}

typedef struct {
    int shown;          /* >= 1 (1 for 0 or 1 monitor; N for 2..max_slots) */
    bool is_empty;      /* true when monitor_count == 0 */
    bool overflow;      /* true when monitor_count > max_slots */
    int overflow_rem;   /* extra monitors collapsed into final '+N' slot */
    double cell_w;      /* fixed width per slot */
    double pill_w;      /* outer rounded rect stroke path width */
    double pill_h;      /* outer rounded rect stroke path height */
    double img_w;       /* NSImage width in points */
    double img_h;       /* NSImage height in points (20.0) */
    double status_len;  /* -2.0 (NSSquareStatusItemLength) for <=1, else img_w + 4.0 */
} PillLayout;

static PillLayout pill_compute_layout(int monitor_count, int max_slots) {
    PillLayout L;
    memset(&L, 0, sizeof(L));
    if (monitor_count < 0) monitor_count = 0;
    if (max_slots < 10) max_slots = 10;
    if (max_slots > MAX_APP_MONITORS) max_slots = MAX_APP_MONITORS;

    if (monitor_count == 0) {
        L.shown = 1;
        L.is_empty = true;
    } else if (monitor_count > max_slots) {
        L.shown = max_slots;
        L.overflow = true;
        L.overflow_rem = monitor_count - (max_slots - 1);
    } else {
        L.shown = monitor_count;
    }

    L.img_w = 20.0 * (double)L.shown;
    L.img_h = 20.0;
    /* Keep outer stroke centered at 0.75 pt so ink never clips at 0 or img_w/img_h */
    L.pill_w = L.img_w - 1.5;
    L.pill_h = 18.5;
    L.cell_w = L.pill_w / (double)L.shown;
    L.status_len = (L.shown <= 1) ? -2.0 : (L.img_w + 4.0);
    return L;
}

static bool brightness_set_nickname(const char *hardware_id, const char *nickname) {
    if (!hardware_id || !*hardware_id || !g_settings) return false;
    char trimmed[64];
    copy_str(trimmed, sizeof(trimmed), nickname ? nickname : "");
    trim_inplace(trimmed);

    bool changed = false;
    bool rejected = false;
    settings_lock();
    for (int k = 0; k < g_settings->known_monitor_count; k++) {
        if (strcasecmp(g_settings->known_monitors[k].hardware_id, hardware_id) == 0) {
            KnownMonitorEntry *km = &g_settings->known_monitors[k];
            if (km->is_internal) {
                rejected = true;
                break;
            }
            if (strcmp(km->nickname, trimmed) != 0) {
                copy_str(km->nickname, sizeof(km->nickname), trimmed);
                copy_str(km->display_name, sizeof(km->display_name),
                         km->nickname[0] ? km->nickname : km->system_model_name);
                changed = true;
            }
            break;
        }
    }
    settings_unlock();

    if (rejected) return false;

    pthread_mutex_lock(&g_cs);
    for (int m = 0; m < g_monitorCount; m++) {
        if (strcasecmp(g_monitors[m].hardware_id, hardware_id) == 0) {
            if (!g_monitors[m].is_internal) {
                copy_str(g_monitors[m].nickname, sizeof(g_monitors[m].nickname), trimmed);
                copy_str(g_monitors[m].display_name, sizeof(g_monitors[m].display_name),
                         trimmed[0] ? trimmed : g_monitors[m].model_name);
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_cs);

    return changed;
}

static bool brightness_forget_monitor(const char *hardware_id) {
    if (!hardware_id || !*hardware_id || !g_settings) return false;
    bool removed = false;

    settings_lock();
    for (int k = 0; k < g_settings->known_monitor_count; k++) {
        KnownMonitorEntry *km = &g_settings->known_monitors[k];
        if (strcasecmp(km->hardware_id, hardware_id) == 0 ||
            (km->legacy_id[0] && strcasecmp(km->legacy_id, hardware_id) == 0)) {
            memmove(&g_settings->known_monitors[k], &g_settings->known_monitors[k + 1],
                    sizeof(KnownMonitorEntry) * (size_t)(g_settings->known_monitor_count - k - 1));
            g_settings->known_monitor_count--;
            removed = true;
            break;
        }
    }
    settings_unlock();

    if (removed) settings_save_locked(g_settings);
    return removed;
}

/* ============================================================================
 * SECTION 6: Carbon Global Hotkeys & Bidirectional Accelerator Mapping
 * ============================================================================ */

typedef struct {
    uint16_t vk;
    const char *name;
    bool safe_unmodified;
} KeyMapEntry;

static const KeyMapEntry g_keyMap[] = {
    { kVK_ANSI_A, "A", false }, { kVK_ANSI_B, "B", false }, { kVK_ANSI_C, "C", false },
    { kVK_ANSI_D, "D", false }, { kVK_ANSI_E, "E", false }, { kVK_ANSI_F, "F", false },
    { kVK_ANSI_G, "G", false }, { kVK_ANSI_H, "H", false }, { kVK_ANSI_I, "I", false },
    { kVK_ANSI_J, "J", false }, { kVK_ANSI_K, "K", false }, { kVK_ANSI_L, "L", false },
    { kVK_ANSI_M, "M", false }, { kVK_ANSI_N, "N", false }, { kVK_ANSI_O, "O", false },
    { kVK_ANSI_P, "P", false }, { kVK_ANSI_Q, "Q", false }, { kVK_ANSI_R, "R", false },
    { kVK_ANSI_S, "S", false }, { kVK_ANSI_T, "T", false }, { kVK_ANSI_U, "U", false },
    { kVK_ANSI_V, "V", false }, { kVK_ANSI_W, "W", false }, { kVK_ANSI_X, "X", false },
    { kVK_ANSI_Y, "Y", false }, { kVK_ANSI_Z, "Z", false },

    { kVK_ANSI_0, "0", false }, { kVK_ANSI_1, "1", false }, { kVK_ANSI_2, "2", false },
    { kVK_ANSI_3, "3", false }, { kVK_ANSI_4, "4", false }, { kVK_ANSI_5, "5", false },
    { kVK_ANSI_6, "6", false }, { kVK_ANSI_7, "7", false }, { kVK_ANSI_8, "8", false },
    { kVK_ANSI_9, "9", false },

    { kVK_F1, "F1", true },   { kVK_F2, "F2", true },   { kVK_F3, "F3", true },
    { kVK_F4, "F4", true },   { kVK_F5, "F5", true },   { kVK_F6, "F6", true },
    { kVK_F7, "F7", true },   { kVK_F8, "F8", true },   { kVK_F9, "F9", true },
    { kVK_F10, "F10", true }, { kVK_F11, "F11", true }, { kVK_F12, "F12", true },
    { kVK_F13, "F13", true }, { kVK_F14, "F14", true }, { kVK_F15, "F15", true },
    { kVK_F16, "F16", true }, { kVK_F17, "F17", true }, { kVK_F18, "F18", true },
    { kVK_F19, "F19", true }, { kVK_F20, "F20", true },

    { kVK_LeftArrow,  "Left", false },
    { kVK_RightArrow, "Right", false },
    { kVK_UpArrow,    "Up", false },
    { kVK_DownArrow,  "Down", false },
    { kVK_PageUp,     "PageUp", false },
    { kVK_PageDown,   "PageDown", false },
    { kVK_Home,       "Home", false },
    { kVK_End,        "End", false },
    { kVK_Space,      "Space", false },
    { kVK_Return,     "Enter", false },
    { kVK_Tab,        "Tab", false },
    { kVK_Delete,     "Backspace", false },
    { kVK_ForwardDelete, "Delete", false },
    { kVK_Escape,     "Escape", false },

    { kVK_ANSI_Equal,        "Plus", false },
    { kVK_ANSI_Minus,        "Minus", false },
    { kVK_ANSI_LeftBracket,  "[", false },
    { kVK_ANSI_RightBracket, "]", false },
    { kVK_ANSI_Backslash,    "\\", false },
    { kVK_ANSI_Semicolon,    ";", false },
    { kVK_ANSI_Quote,        "'", false },
    { kVK_ANSI_Comma,        ",", false },
    { kVK_ANSI_Period,       ".", false },
    { kVK_ANSI_Slash,        "/", false },
    { kVK_ANSI_Grave,        "`", false },

    { kVK_ANSI_Keypad0,        "num0", false },
    { kVK_ANSI_Keypad1,        "num1", false },
    { kVK_ANSI_Keypad2,        "num2", false },
    { kVK_ANSI_Keypad3,        "num3", false },
    { kVK_ANSI_Keypad4,        "num4", false },
    { kVK_ANSI_Keypad5,        "num5", false },
    { kVK_ANSI_Keypad6,        "num6", false },
    { kVK_ANSI_Keypad7,        "num7", false },
    { kVK_ANSI_Keypad8,        "num8", false },
    { kVK_ANSI_Keypad9,        "num9", false },
    { kVK_ANSI_KeypadPlus,     "numadd", false },
    { kVK_ANSI_KeypadMinus,    "numsub", false },
    { kVK_ANSI_KeypadMultiply, "nummult", false },
    { kVK_ANSI_KeypadDivide,   "numdiv", false },
    { kVK_ANSI_KeypadDecimal,  "numdec", false },
    { kVK_ANSI_KeypadEnter,    "numenter", false },
    { kVK_ANSI_KeypadClear,    "numclear", false }
};

static const KeyMapEntry *find_keymap_by_vk(uint16_t vk) {
    for (size_t i = 0; i < sizeof(g_keyMap) / sizeof(g_keyMap[0]); i++) {
        if (g_keyMap[i].vk == vk) return &g_keyMap[i];
    }
    return NULL;
}

static bool parse_mac_vk(const char *tok, uint32_t *out_vk, bool *out_safe_unmod) {
    if (!tok || !*tok) return false;
    if (strcmp(tok, "+") == 0 || strcmp(tok, "=") == 0) {
        *out_vk = kVK_ANSI_Equal;
        if (out_safe_unmod) *out_safe_unmod = false;
        return true;
    }
    if (strcmp(tok, "-") == 0) {
        *out_vk = kVK_ANSI_Minus;
        if (out_safe_unmod) *out_safe_unmod = false;
        return true;
    }
    if (strcasecmp(tok, "Return") == 0) {
        *out_vk = kVK_Return;
        if (out_safe_unmod) *out_safe_unmod = false;
        return true;
    }
    if (strcasecmp(tok, "Esc") == 0) {
        *out_vk = kVK_Escape;
        if (out_safe_unmod) *out_safe_unmod = false;
        return true;
    }
    if (strncasecmp(tok, "KeyCode_", 8) == 0 && isdigit((unsigned char)tok[8])) {
        int v = atoi(tok + 8);
        if (v >= 0 && v <= 255) {
            *out_vk = (uint32_t)v;
            if (out_safe_unmod) *out_safe_unmod = false;
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(g_keyMap) / sizeof(g_keyMap[0]); i++) {
        if (strcasecmp(tok, g_keyMap[i].name) == 0) {
            *out_vk = g_keyMap[i].vk;
            if (out_safe_unmod) *out_safe_unmod = g_keyMap[i].safe_unmodified;
            return true;
        }
    }
    return false;
}

static bool hotkeys_format_accel(uint32_t vk, uint32_t carbon_mods, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    const KeyMapEntry *km = find_keymap_by_vk((uint16_t)vk);
    char fallback[24];
    const char *kname = km ? km->name : NULL;
    if (!kname) {
        snprintf(fallback, sizeof(fallback), "KeyCode_%u", (unsigned)vk);
        kname = fallback;
    }
    snprintf(out, cap, "%s%s%s%s%s",
             (carbon_mods & controlKey) ? "Ctrl+" : "",
             (carbon_mods & optionKey)  ? "Opt+"  : "",
             (carbon_mods & shiftKey)   ? "Shift+": "",
             (carbon_mods & cmdKey)     ? "Cmd+"  : "",
             kname);
    return true;
}

static bool hotkeys_parse_accelerator(const char *accel, uint32_t *out_mods, uint32_t *out_vk) {
    if (!accel || !*accel || !out_mods || !out_vk) return false;

    /* Decode \u002B escapes from imported JSON */
    char decoded[128];
    size_t d = 0;
    for (size_t s = 0; accel[s] && d + 1 < sizeof(decoded); s++) {
        if (accel[s] == '\\' && (accel[s + 1] == 'u' || accel[s + 1] == 'U') &&
            accel[s + 2] == '0' && accel[s + 3] == '0' && accel[s + 4] == '2' &&
            (accel[s + 5] == 'b' || accel[s + 5] == 'B')) {
            decoded[d++] = '+';
            s += 5;
        } else {
            decoded[d++] = accel[s];
        }
    }
    decoded[d] = '\0';

    uint32_t mods = 0;
    uint32_t vk = 0;
    bool has_vk = false;
    bool safe_unmod = false;
    const char *p = decoded;

    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        char tok[64];
        size_t tlen = 0;
        if (*p == '+') {
            tok[tlen++] = '+';
            p++;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '+') p++;
        } else {
            while (*p && *p != '+') {
                if (tlen + 1 < sizeof(tok)) tok[tlen++] = *p;
                p++;
            }
            while (tlen > 0 && (tok[tlen - 1] == ' ' || tok[tlen - 1] == '\t')) tlen--;
            if (*p == '+') p++;
        }
        tok[tlen] = '\0';
        if (tlen == 0) continue;

        if (strcasecmp(tok, "Ctrl") == 0 || strcasecmp(tok, "Control") == 0) {
            mods |= controlKey;
        } else if (strcasecmp(tok, "Opt") == 0 || strcasecmp(tok, "Option") == 0 ||
                   strcasecmp(tok, "Alt") == 0 || strcasecmp(tok, "Menu") == 0) {
            mods |= optionKey;
        } else if (strcasecmp(tok, "Shift") == 0) {
            mods |= shiftKey;
        } else if (strcasecmp(tok, "Cmd") == 0 || strcasecmp(tok, "Command") == 0 ||
                   strcasecmp(tok, "Super") == 0 || strcasecmp(tok, "Win") == 0 ||
                   strcasecmp(tok, "Meta") == 0 || strcasecmp(tok, "CommandOrControl") == 0) {
            mods |= cmdKey;
        } else {
            if (has_vk) return false;
            if (!parse_mac_vk(tok, &vk, &safe_unmod)) return false;
            has_vk = true;
        }
    }

    if (!has_vk) return false;
    /* Guard against capturing bare typing keys (A-Z, 0-9, Space, etc.) without Ctrl/Opt/Cmd */
    if ((mods & (controlKey | optionKey | cmdKey)) == 0 && !safe_unmod) return false;

    *out_mods = mods;
    *out_vk = vk;
    return true;
}

typedef struct {
    EventHotKeyRef ref;
    uint32_t hotkey_id;
    uint32_t vk;
    uint32_t mods;
    int ref_count;
    bool registered;
} RegisteredHotkeySlot;

static RegisteredHotkeySlot g_regSlots[MAX_SHORTCUT_RULES];
static int g_regSlotCount = 0;
static EventHandlerRef g_hotkeyHandlerRef = NULL;
static bool g_hotkeysSuspended = false;

static OSStatus on_carbon_hotkey(EventHandlerCallRef next, EventRef ev, void *userData) {
    (void)next; (void)userData;
    EventHotKeyID hid;
    OSStatus err = GetEventParameter(ev, kEventParamDirectObject, typeEventHotKeyID,
                                     NULL, sizeof(hid), NULL, &hid);
    if (err != noErr || !g_settings || g_hotkeysSuspended) return noErr;

    typedef struct {
        char target[128];
        int feature;
        int action;
        int value;
    } ExecRule;
    ExecRule to_exec[MAX_SHORTCUT_RULES];
    int nexec = 0;

    settings_lock();
    for (int i = 0; i < g_settings->shortcut_count && nexec < MAX_SHORTCUT_RULES; i++) {
        const BrightnessShortcutRule *r = &g_settings->shortcuts[i];
        if (r->enabled && r->is_registered && r->hotkey_id == hid.id) {
            copy_str(to_exec[nexec].target, sizeof(to_exec[nexec].target), r->target_monitor_id);
            to_exec[nexec].feature = (int)r->feature;
            to_exec[nexec].action = (int)r->action;
            to_exec[nexec].value = r->value;
            nexec++;
        }
    }
    settings_unlock();

    for (int k = 0; k < nexec; k++) {
        app_log("hotkey id=%u -> feat=%d act=%d val=%d target='%s'",
                hid.id, to_exec[k].feature, to_exec[k].action, to_exec[k].value, to_exec[k].target);
        brightness_adjust_feature(to_exec[k].target, to_exec[k].feature, to_exec[k].action, to_exec[k].value);
    }
    return noErr;
}

static void unregister_all_hotkeys(void) {
    for (int i = 0; i < g_regSlotCount; i++) {
        if (g_regSlots[i].ref) {
            UnregisterEventHotKey(g_regSlots[i].ref);
            g_regSlots[i].ref = NULL;
        }
    }
    g_regSlotCount = 0;
}

static void hotkeys_reload(void) {
    unregister_all_hotkeys();
    if (!g_settings || g_hotkeysSuspended) return;

    settings_lock();
    for (int i = 0; i < g_settings->shortcut_count && i < MAX_SHORTCUT_RULES; i++) {
        BrightnessShortcutRule *r = &g_settings->shortcuts[i];
        r->is_registered = false;
        r->is_valid = false;
        r->is_shared = false;
        r->hotkey_id = 0;
        if (!r->enabled || !r->accelerator[0]) continue;

        uint32_t mods = 0, vk = 0;
        r->is_valid = hotkeys_parse_accelerator(r->accelerator, &mods, &vk);
        if (!r->is_valid) continue;

        /* Deduplicate Carbon registrations by (vk, mods) so shared rules fire together */
        int slot_idx = -1;
        for (int s = 0; s < g_regSlotCount; s++) {
            if (g_regSlots[s].vk == vk && g_regSlots[s].mods == mods) {
                slot_idx = s;
                break;
            }
        }
        if (slot_idx < 0 && g_regSlotCount < MAX_SHORTCUT_RULES) {
            slot_idx = g_regSlotCount++;
            memset(&g_regSlots[slot_idx], 0, sizeof(RegisteredHotkeySlot));
            g_regSlots[slot_idx].vk = vk;
            g_regSlots[slot_idx].mods = mods;
            g_regSlots[slot_idx].hotkey_id = (uint32_t)(slot_idx + 1);
            EventHotKeyID hid = { 'M1DW', g_regSlots[slot_idx].hotkey_id };
            OSStatus st = RegisterEventHotKey(vk, mods, hid, GetApplicationEventTarget(),
                                              kEventHotKeyExclusive, &g_regSlots[slot_idx].ref);
            g_regSlots[slot_idx].registered = (st == noErr && g_regSlots[slot_idx].ref != NULL);
            if (!g_regSlots[slot_idx].registered) {
                app_log("hotkeys: FAILED RegisterEventHotKey '%s' vk=%u mods=0x%x status=%d",
                        r->accelerator, vk, mods, (int)st);
            }
        }
        if (slot_idx >= 0) {
            g_regSlots[slot_idx].ref_count++;
            r->hotkey_id = g_regSlots[slot_idx].hotkey_id;
            r->is_registered = g_regSlots[slot_idx].registered;
        }
    }

    for (int i = 0; i < g_settings->shortcut_count && i < MAX_SHORTCUT_RULES; i++) {
        BrightnessShortcutRule *r = &g_settings->shortcuts[i];
        if (r->hotkey_id > 0) {
            int s = (int)r->hotkey_id - 1;
            if (s >= 0 && s < g_regSlotCount && g_regSlots[s].ref_count > 1) {
                r->is_shared = true;
            }
        }
    }
    settings_unlock();
}

static void hotkeys_init(AppSettings *settings) {
    g_settings = settings;
    g_hotkeysSuspended = false;
    if (!g_hotkeyHandlerRef) {
        EventTypeSpec spec = { kEventClassKeyboard, kEventHotKeyPressed };
        InstallApplicationEventHandler(NewEventHandlerUPP(on_carbon_hotkey), 1, &spec, NULL, &g_hotkeyHandlerRef);
    }
    hotkeys_reload();
}

static void hotkeys_suspend(bool pause) {
    if (g_hotkeysSuspended == pause) return;
    g_hotkeysSuspended = pause;
    if (pause) unregister_all_hotkeys();
    else hotkeys_reload();
}

static void hotkeys_cleanup(void) {
    unregister_all_hotkeys();
    if (g_hotkeyHandlerRef) {
        RemoveEventHandler(g_hotkeyHandlerRef);
        g_hotkeyHandlerRef = NULL;
    }
}

/* ============================================================================
 * SECTION 7: Pure-C Cocoa GUI (Menu Bar Tray + Settings Window + Hotkey Box)
 * ============================================================================ */

#ifndef M1DDC_GUI_TEST

#define MAX_MENU_SLIDERS        128
#define TAG_MENU_SLIDER_BASE    10000
#define TAG_MON_NICK_BASE       1100
#define TAG_MON_SLIDER_BASE     1200
#define TAG_MON_REMOVE_BASE     1300
#define TAG_HK_CLEAR_BASE       21000
#define TAG_HK_DELETE_BASE      22000
#define TAG_HK_ENABLE_BASE      23000
#define TAG_HK_FEATURE_BASE     24000
#define TAG_HK_TARGET_BASE      25000
#define TAG_HK_ACTION_BASE      26000
#define TAG_HK_VAL_BASE         27000
#define TAG_HK_STEPPER_BASE     28000
#define TAG_HK_POWER_BASE       29000
#define TAG_HK_MUTE_BASE        30000
#define TAG_HK_INPUT_PRE_BASE   31000
#define TAG_HK_UNIT_BASE        32000
#define TAG_SL_CHK_BASE         33000
#define TAG_SL_FILTER_BASE      34000
#define TAG_SL_SYS_FILTER_CHK   34500
#define TAG_PR_ENABLE_BASE      35000
#define TAG_PR_BROWSE_BASE      35100
#define TAG_PR_RUNNING_BASE     35200
#define TAG_PR_TARGET_BASE      35300
#define TAG_PR_BRI_BASE         35400
#define TAG_PR_CON_BASE         35500
#define TAG_PR_GAMMA_BASE       35600
#define TAG_PR_NS_BASE          35700
#define TAG_PR_DEL_BASE         35800
#define TAG_SC_ENABLE_BASE      36000
#define TAG_SC_TIME_BASE        36100
#define TAG_SC_TARGET_BASE      36200
#define TAG_SC_BRI_BASE         36300
#define TAG_SC_CON_BASE         36400
#define TAG_SC_GAMMA_BASE       36500
#define TAG_SC_DEL_BASE         36600
#define TAG_SC_PRESET_BASE      36700
#define TAG_PR_NAME_BASE        35900
#define TAG_TR_PRESET_BASE      39000
#define TAG_TR_TYPE_BASE        39100
#define TAG_TR_BROWSE_BASE      39200
#define TAG_TR_RUNNING_BASE     39300
#define TAG_TR_TIME_BASE        39400
#define TAG_TR_ENABLE_BASE      39500
#define TAG_TR_DEL_BASE         39600
#define TAG_SL_DEFAULT_CHK      34600
#define TAG_MSL_TARGET_BASE     37000
#define TAG_MSL_FEAT_BASE       37100
#define TAG_MSL_DEL_BASE        37200
#define TAG_CG_NAME_BASE        38000
#define TAG_CG_R_BASE           38100
#define TAG_CG_G_BASE           38200
#define TAG_CG_B_BASE           38300
#define TAG_CG_GAMMA_BASE       38400
#define TAG_CG_INV_BASE         38500
#define TAG_CG_DEL_BASE         38600
#define TAG_CG_EDIT_BASE        38700
#define TAG_CG_SL_R_BASE        38800
#define TAG_CG_SL_G_BASE        38850
#define TAG_CG_SL_B_BASE        38900
#define TAG_CG_SL_GAMMA_BASE    38950
#define TAG_CLICK_PRESET_LEFT   505
#define TAG_CLICK_PRESET_RIGHT  506

static AppSettings g_appSettings;
static id g_uiTarget = nil;
static id g_statusItem = nil;
static id g_statusMenu = nil;
static id g_settingsWnd = nil;
static id g_tabSegCtrl = nil;
static id g_scrollView = nil;
static id g_docView = nil;
static int g_activeTab = 0;

static bool g_suppressUiEvents = false;
static bool g_pendingUiRebuild = false;

static char g_menuSliderIds[MAX_MENU_SLIDERS][128];
static int  g_menuSliderFeatures[MAX_MENU_SLIDERS];
static id   g_menuSliderLabels[MAX_MENU_SLIDERS];
static int  g_menuSliderCount = 0;

typedef struct {
    char id[64];
    id targetPop;
    id runningPop;
    id appLbl;
    char target_ids[MAX_KNOWN_MONITORS + 2][128];
    int target_count;
    char run_bundles[64][128];
    char run_names[64][128];
    int run_count;
} UiPresetCard;

typedef struct {
    char id[64];
    id targetPop;
    char target_ids[MAX_KNOWN_MONITORS + 2][128];
    int target_count;
} UiSchedCard;

typedef struct {
    char id[64];
    id runningPop;
    char run_bundles[64][128];
    char run_names[64][128];
    int run_count;
} UiTriggerRow;

static UiPresetCard *g_uiPresets = NULL;
static int           g_uiPresetCount = 0;
static UiTriggerRow *g_uiTriggers = NULL;
static int           g_uiTriggerCount = 0;
static UiSchedCard  *g_uiScheds = NULL;
static int           g_uiSchedCount = 0;
static UiSchedCard  *g_uiMenuSliders = NULL;
static int           g_uiMenuSliderCount = 0;
static char          g_uiCustomGammaIds[MAX_CUSTOM_GAMMA_FILTERS][64];
static id            g_uiCustomGammaPreviews[MAX_CUSTOM_GAMMA_FILTERS];
static id            g_uiCustomGammaNameBoxes[MAX_CUSTOM_GAMMA_FILTERS];
static id            g_uiCustomGammaNameFields[MAX_CUSTOM_GAMMA_FILTERS];
static id            g_uiCustomGammaValLabels[MAX_CUSTOM_GAMMA_FILTERS][4];
static char          g_expandedCustomGammaId[64] = "";
static int           g_uiCustomGammaCount = 0;
static char          g_uiClickPresetIds[MAX_APP_PRESETS][64];
static int           g_uiClickPresetCount = 0;

typedef struct {
    char hardware_id[128];
    bool is_connected;
    id nickField;
    id slider;
    id valLabel;
} UiMonRow;

typedef struct {
    char rule_id[64];
    int rule_index;
    id box;
    id recorder;
    id enableChk;
    id statusLbl;
    id featurePop;
    id targetPop;
    id actionPop;
    id valField;
    id stepper;
    id unitPop;
    id powerPop;
    id mutePop;
    id inputPresetPop;
    char target_ids[MAX_KNOWN_MONITORS + 2][128];
    int target_count;
} UiRuleCard;

static UiMonRow  *g_uiMonRows = NULL;
static int        g_uiMonCount = 0;
static UiRuleCard *g_uiCards = NULL;
static int        g_uiCardCount = 0;

static id g_genLoginChk = nil;
static id g_genWaitField = nil;
static id g_genWaitStepper = nil;
static id g_genStatusLbl = nil;

static uint64_t g_reconfigSeq = 0;
static uint64_t g_retrySeq = 0;

static void rebuild_settings_page(bool reset_scroll);
static void settings_ui_show(void);
static void update_card_status_lbl(const UiRuleCard *c);
static void update_tray_pill_icon(bool force_tooltip);

static void cg_preview_apply_lut_pixel(const CGGammaValue *r, const CGGammaValue *g, const CGGammaValue *b,
                                       uint8_t *px) {
    px[0] = (uint8_t)(r[px[0]] * 255.0f + 0.5f);
    px[1] = (uint8_t)(g[px[1]] * 255.0f + 0.5f);
    px[2] = (uint8_t)(b[px[2]] * 255.0f + 0.5f);
}

static void gamma_preview_draw_imp(id self, SEL _cmd, CGRect dirty) {
    (void)_cmd; (void)dirty;
    int idx = -1;
    for (int p = 0; p < g_uiCustomGammaCount; p++) {
        if (g_uiCustomGammaPreviews[p] == self) { idx = p; break; }
    }
    if (idx < 0) return;

    CustomGammaFilter f;
    memset(&f, 0, sizeof(f));
    f.red_pct = 100; f.green_pct = 100; f.blue_pct = 100; f.gamma_x100 = 100;
    settings_lock();
    for (int i = 0; i < g_appSettings.custom_gamma_count; i++) {
        if (strcmp(g_appSettings.custom_gammas[i].id, g_uiCustomGammaIds[idx]) == 0) {
            f = g_appSettings.custom_gammas[i];
            break;
        }
    }
    settings_unlock();

    CGGammaValue rl[256], gl[256], bl[256];
    float rs = (float)f.red_pct / 100.0f;
    float gs = (float)f.green_pct / 100.0f;
    float bs = (float)f.blue_pct / 100.0f;
    float gv = (float)(f.gamma_x100 > 0 ? f.gamma_x100 : 100) / 100.0f;
    for (int i = 0; i < 256; i++) {
        float x = (float)i / 255.0f;
        float y = f.invert ? (1.0f - powf(x, gv)) : powf(x, gv);
        rl[i] = y * rs;
        gl[i] = y * gs;
        bl[i] = y * bs;
    }

    CGRect bounds = rmsg0(self, "bounds");
    int bw = (int)bounds.size.width;
    int bh = (int)bounds.size.height;
    if (bw < 60 || bh < 16) return;

    /* Render 1x/logical demo (left: rainbow lines + gray ramp, right: black text on white) */
    size_t stride = (size_t)bw * 4;
    uint8_t *buf = (uint8_t *)calloc((size_t)bh, stride);
    if (!buf) return;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef bmp = CGBitmapContextCreate(buf, (size_t)bw, (size_t)bh, 8, stride, cs,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (!bmp) { CGColorSpaceRelease(cs); free(buf); return; }

    int splitX = (int)(bw * 0.54);
    int gap = 6;

    /* Right half: black text on white background */
    CGContextSetRGBFillColor(bmp, 1.0, 1.0, 1.0, 1.0);
    CGContextFillRect(bmp, CGRectMake(splitX + gap, 0, bw - (splitX + gap), bh));
    id nsCtx = ((id (*)(id, SEL, CGContextRef, BOOL))(void *)objc_msgSend)(
        C("NSGraphicsContext"), S("graphicsContextWithCGContext:flipped:"), bmp, NO);
    if (nsCtx) {
        id prevCtx = msg0(C("NSGraphicsContext"), "currentContext");
        vmsg1_id(C("NSGraphicsContext"), "setCurrentContext:", nsCtx);
        id font = ((id (*)(id, SEL, double, double))(void *)objc_msgSend)(
            C("NSFont"), S("systemFontOfSize:weight:"), 12.5, AK_FONT_SEMIBOLD);
        id pstyle = msg0(msg0(C("NSMutableParagraphStyle"), "alloc"), "init");
        vmsg1_int(pstyle, "setAlignment:", AK_AlignCenter);
        id attrs = msg0(C("NSMutableDictionary"), "dictionary");
        ((void (*)(id, SEL, id, id))(void *)objc_msgSend)(attrs, S("setObject:forKey:"), font, ns_str("NSFont"));
        ((void (*)(id, SEL, id, id))(void *)objc_msgSend)(attrs, S("setObject:forKey:"), msg0(C("NSColor"), "blackColor"), ns_str("NSColor"));
        ((void (*)(id, SEL, id, id))(void *)objc_msgSend)(attrs, S("setObject:forKey:"), pstyle, ns_str("NSParagraphStyle"));
        vmsg0(pstyle, "release");
        CGRect tr = CGRectMake(splitX + gap + 2, (bh - 16.0) * 0.5, bw - (splitX + gap) - 4, 16.0);
        ((void (*)(id, SEL, CGRect, id))(void *)objc_msgSend)(ns_str("Aa Bb 123 — Demo Text"), S("drawInRect:withAttributes:"), tr, attrs);
        vmsg1_id(C("NSGraphicsContext"), "setCurrentContext:", prevCtx);
    }

    /* Left half: rainbow stripes (top 70%) + grayscale ramp (bottom 30%) */
    static const uint8_t rainbow[7][3] = {
        { 255,  45,  45 }, { 255, 145,   0 }, { 255, 225,   0 },
        {  30, 215,  70 }, {   0, 210, 235 }, {  45, 115, 255 }, { 195,  60, 255 }
    };
    int rampH = (int)(bh * 0.30);
    for (int y = 0; y < bh; y++) {
        for (int x = 0; x < splitX; x++) {
            uint8_t *px = buf + (size_t)y * stride + (size_t)x * 4;
            if (y < rampH) {
                uint8_t gval = (uint8_t)((x * 255) / (splitX > 1 ? splitX - 1 : 1));
                px[0] = gval; px[1] = gval; px[2] = gval; px[3] = 255;
            } else {
                int band = (x * 7) / (splitX > 0 ? splitX : 1);
                if (band > 6) band = 6;
                px[0] = rainbow[band][0];
                px[1] = rainbow[band][1];
                px[2] = rainbow[band][2];
                px[3] = 255;
            }
        }
    }

    /* Apply the exact gamma LUT to every pixel (skip the gap column) */
    for (int y = 0; y < bh; y++) {
        for (int x = 0; x < bw; x++) {
            if (x >= splitX && x < splitX + gap) continue;
            uint8_t *px = buf + (size_t)y * stride + (size_t)x * 4;
            cg_preview_apply_lut_pixel(rl, gl, bl, px);
        }
    }

    CGImageRef cgImg = CGBitmapContextCreateImage(bmp);
    CGContextRelease(bmp);
    CGColorSpaceRelease(cs);
    free(buf);
    if (!cgImg) return;

    id cur = msg0(C("NSGraphicsContext"), "currentContext");
    CGContextRef outCtx = cur ? ((CGContextRef (*)(id, SEL))(void *)objc_msgSend)(cur, S("CGContext")) : NULL;
    if (outCtx) {
        CGContextSaveGState(outCtx);
        id clip = ((id (*)(id, SEL, CGRect, double, double))(void *)objc_msgSend)(
            C("NSBezierPath"), S("bezierPathWithRoundedRect:xRadius:yRadius:"), bounds, 4.0, 4.0);
        vmsg0(clip, "addClip");
        CGContextDrawImage(outCtx, bounds, cgImg);
        CGContextRestoreGState(outCtx);
    }
    CGImageRelease(cgImg);
}

static void apply_cg_name_vector_colors(int idx) {
    if (idx < 0 || idx >= g_uiCustomGammaCount) return;
    CustomGammaFilter f;
    memset(&f, 0, sizeof(f));
    f.red_pct = 100; f.green_pct = 100; f.blue_pct = 100; f.gamma_x100 = 100;
    settings_lock();
    for (int i = 0; i < g_appSettings.custom_gamma_count; i++) {
        if (strcmp(g_appSettings.custom_gammas[i].id, g_uiCustomGammaIds[idx]) == 0) {
            f = g_appSettings.custom_gammas[i];
            break;
        }
    }
    settings_unlock();

    float rs = (float)f.red_pct / 100.0f;
    float gs = (float)f.green_pct / 100.0f;
    float bs = (float)f.blue_pct / 100.0f;
    float fgY = f.invert ? 1.0f : 0.0f;
    float bgY = f.invert ? 0.0f : 1.0f;
    id fgCol = ((id (*)(id, SEL, double, double, double, double))(void *)objc_msgSend)(
        C("NSColor"), S("colorWithSRGBRed:green:blue:alpha:"),
        (double)(fgY * rs), (double)(fgY * gs), (double)(fgY * bs), 1.0);
    id bgCol = ((id (*)(id, SEL, double, double, double, double))(void *)objc_msgSend)(
        C("NSColor"), S("colorWithSRGBRed:green:blue:alpha:"),
        (double)(bgY * rs), (double)(bgY * gs), (double)(bgY * bs), 1.0);
    if (g_uiCustomGammaNameBoxes[idx]) vmsg1_id(g_uiCustomGammaNameBoxes[idx], "setFillColor:", bgCol);
    if (g_uiCustomGammaNameFields[idx]) vmsg1_id(g_uiCustomGammaNameFields[idx], "setTextColor:", fgCol);
}

static void refresh_custom_gamma_preview(int idx) {
    if (idx >= 0 && idx < g_uiCustomGammaCount) {
        apply_cg_name_vector_colors(idx);
        if (g_uiCustomGammaPreviews[idx]) {
            vmsg1_bool(g_uiCustomGammaPreviews[idx], "setNeedsDisplay:", YES);
        }
    }
}

/* HotkeyRecorderView ivar helpers */
static ptrdiff_t g_hkBoxIvarOffset = -1;
typedef struct {
    char rule_id[64];
    char accel[128];
    char saved_accel[128];
    bool is_recording;
    uint32_t preview_mods;
} HotkeyBoxState;

static HotkeyBoxState *hkbox_state(id self) {
    if (!self || g_hkBoxIvarOffset < 0) return NULL;
    return *(HotkeyBoxState **)((char *)self + g_hkBoxIvarOffset);
}

static void hkbox_set_state(id self, HotkeyBoxState *st) {
    if (!self || g_hkBoxIvarOffset < 0) return;
    *(HotkeyBoxState **)((char *)self + g_hkBoxIvarOffset) = st;
}

static bool ui_is_editing_or_recording(void) {
    if (!g_settingsWnd) return false;
    id fr = msg0(g_settingsWnd, "firstResponder");
    if (!fr) return false;
    Class hkCls = objc_getClass("M1DdcHotkeyView");
    if (hkCls && ((BOOL (*)(id, SEL, Class))(void *)objc_msgSend)(fr, S("isKindOfClass:"), hkCls)) {
        return true;
    }
    Class tvCls = objc_getClass("NSTextView");
    if (tvCls && ((BOOL (*)(id, SEL, Class))(void *)objc_msgSend)(fr, S("isKindOfClass:"), tvCls)) {
        return true;
    }
    return false;
}

/* Display Reconfiguration & Delayed Wake Retry */
typedef struct { uint64_t seq; } SeqBox;

static void reconfig_retry_cb(void *ctx) {
    SeqBox *b = (SeqBox *)ctx;
    uint64_t seq = b ? b->seq : 0;
    free(b);
    if (seq != g_retrySeq) return;
    brightness_request_refresh();
}

/* Main-thread UI sync queued from worker thread via GCD */
typedef struct {
    bool full_refresh;
    char hw_id[128];
    int brightness;
} MainSyncMsg;

static void main_sync_cb(void *ctx) {
    MainSyncMsg *m = (MainSyncMsg *)ctx;
    if (!m) return;

    if (m->full_refresh) {
        update_tray_pill_icon(true);
        if (g_settingsWnd) {
            if (ui_is_editing_or_recording()) {
                g_pendingUiRebuild = true;
            } else {
                rebuild_settings_page(false);
            }
        }
        if (m->brightness != 0) {
            /* Some monitors take ~1s after link-up/wake to start answering DDC/CI */
            g_retrySeq++;
            SeqBox *rb = (SeqBox *)malloc(sizeof(SeqBox));
            if (rb) {
                rb->seq = g_retrySeq;
                dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 1500LL * NSEC_PER_MSEC),
                                 dispatch_get_main_queue(), rb, reconfig_retry_cb);
            }
        }
    } else if (m->hw_id[0]) {
        char txt[32];
        snprintf(txt, sizeof(txt), "%d", m->brightness);

        for (int i = 0; i < g_uiMonCount && g_uiMonRows; i++) {
            if (g_uiMonRows[i].is_connected && strcasecmp(g_uiMonRows[i].hardware_id, m->hw_id) == 0) {
                if (g_uiMonRows[i].slider && imsg0(g_uiMonRows[i].slider, "integerValue") != m->brightness) {
                    vmsg1_int(g_uiMonRows[i].slider, "setIntegerValue:", m->brightness);
                }
                if (g_uiMonRows[i].valLabel) {
                    vmsg1_id(g_uiMonRows[i].valLabel, "setStringValue:", ns_str(txt));
                }
                break;
            }
        }
        for (int i = 0; i < g_menuSliderCount; i++) {
            if (g_menuSliderFeatures[i] == DDC_FEATURE_BRIGHTNESS &&
                strcasecmp(g_menuSliderIds[i], m->hw_id) == 0 && g_menuSliderLabels[i]) {
                vmsg1_id(g_menuSliderLabels[i], "setStringValue:", ns_str(txt));
                id rowView = msg0(g_menuSliderLabels[i], "superview");
                if (rowView) {
                    id sl = ((id (*)(id, SEL, long))(void *)objc_msgSend)(
                        rowView, S("viewWithTag:"), (long)(TAG_MENU_SLIDER_BASE + i));
                    if (sl && imsg0(sl, "integerValue") != m->brightness) {
                        vmsg1_int(sl, "setIntegerValue:", m->brightness);
                    }
                }
            }
        }
        update_tray_pill_icon(false);
    }
    free(m);
}

static void dispatch_ui_sync(const char *hw_id, int brightness, bool full_refresh) {
    MainSyncMsg *m = (MainSyncMsg *)calloc(1, sizeof(MainSyncMsg));
    if (!m) return;
    m->full_refresh = full_refresh;
    if (hw_id) copy_str(m->hw_id, sizeof(m->hw_id), hw_id);
    m->brightness = brightness;
    dispatch_async_f(dispatch_get_main_queue(), m, main_sync_cb);
}

static void reconfig_debounced_cb(void *ctx) {
    SeqBox *b = (SeqBox *)ctx;
    uint64_t seq = b ? b->seq : 0;
    free(b);
    if (seq != g_reconfigSeq) return;

    /* Run display enumeration & DDC reads off the main queue so 10+ monitors never stall UI */
    brightness_request_refresh_with_retry(true);
}

static void schedule_debounced_refresh(int delay_ms) {
    g_reconfigSeq++;
    SeqBox *b = (SeqBox *)malloc(sizeof(SeqBox));
    if (!b) return;
    b->seq = g_reconfigSeq;
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ms * NSEC_PER_MSEC),
                     dispatch_get_main_queue(), b, reconfig_debounced_cb);
}

static void on_cg_display_reconfig(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *user) {
    (void)display; (void)user;
    if (flags & kCGDisplayBeginConfigurationFlag) return;
    schedule_debounced_refresh(450);
}

/* Custom NSView (flipped coordinates) */
static BOOL flipped_yes_imp(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return YES;
}

/* Custom HotkeyRecorderView methods */
static BOOL hkbox_accepts_first_imp(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return YES;
}

static BOOL hkbox_become_first_imp(id self, SEL _cmd) {
    (void)_cmd;
    HotkeyBoxState *st = hkbox_state(self);
    if (st) {
        copy_str(st->saved_accel, sizeof(st->saved_accel), st->accel);
        st->is_recording = true;
        st->preview_mods = 0;
        hotkeys_suspend(true);
        vmsg1_bool(self, "setNeedsDisplay:", YES);
    }
    return YES;
}

static BOOL hkbox_resign_first_imp(id self, SEL _cmd) {
    (void)_cmd;
    HotkeyBoxState *st = hkbox_state(self);
    if (st) {
        st->is_recording = false;
        st->preview_mods = 0;
        hotkeys_suspend(false);
        vmsg1_bool(self, "setNeedsDisplay:", YES);
    }
    if (g_pendingUiRebuild && !ui_is_editing_or_recording()) {
        g_pendingUiRebuild = false;
        dispatch_ui_sync(NULL, 0, true);
    }
    return YES;
}

static void hkbox_mousedown_imp(id self, SEL _cmd, id ev) {
    (void)_cmd; (void)ev;
    id wnd = msg0(self, "window");
    if (wnd) ((BOOL (*)(id, SEL, id))(void *)objc_msgSend)(wnd, S("makeFirstResponder:"), self);
}

static void hkbox_draw_imp(id self, SEL _cmd, CGRect dirty) {
    (void)_cmd; (void)dirty;
    HotkeyBoxState *st = hkbox_state(self);
    CGRect bounds = rmsg0(self, "bounds");

    id bg = (st && st->is_recording)
        ? msg0(C("NSColor"), "selectedContentBackgroundColor")
        : msg0(C("NSColor"), "textBackgroundColor");
    if (st && st->is_recording) {
        bg = ((id (*)(id, SEL, double))(void *)objc_msgSend)(
            msg0(C("NSColor"), "controlAccentColor"), S("colorWithAlphaComponent:"), 0.12);
    }
    id border = (st && st->is_recording)
        ? msg0(C("NSColor"), "controlAccentColor")
        : msg0(C("NSColor"), "separatorColor");

    id path = ((id (*)(id, SEL, CGRect, double, double))(void *)objc_msgSend)(
        C("NSBezierPath"), S("bezierPathWithRoundedRect:xRadius:yRadius:"),
        CGRectInset(bounds, 1.0, 1.0), 5.0, 5.0);
    vmsg0(bg, "setFill");
    vmsg0(path, "fill");
    vmsg1_dbl(path, "setLineWidth:", (st && st->is_recording) ? 1.8 : 1.0);
    vmsg0(border, "setStroke");
    vmsg0(path, "stroke");

    char disp[160] = "Click to record...";
    id textCol = msg0(C("NSColor"), "placeholderTextColor");
    if (st && st->is_recording) {
        if (st->preview_mods != 0) {
            snprintf(disp, sizeof(disp), "%s%s%s%s...",
                     (st->preview_mods & controlKey) ? "Ctrl+" : "",
                     (st->preview_mods & optionKey)  ? "Opt+"  : "",
                     (st->preview_mods & shiftKey)   ? "Shift+": "",
                     (st->preview_mods & cmdKey)     ? "Cmd+"  : "");
        } else {
            copy_str(disp, sizeof(disp), "Press shortcut...");
        }
        textCol = msg0(C("NSColor"), "controlAccentColor");
    } else if (st && st->accel[0]) {
        copy_str(disp, sizeof(disp), st->accel);
        textCol = msg0(C("NSColor"), "labelColor");
    }

    id font = ((id (*)(id, SEL, double, double))(void *)objc_msgSend)(
        C("NSFont"), S("systemFontOfSize:weight:"), 12.0,
        (st && st->accel[0] && !st->is_recording) ? AK_FONT_MEDIUM : AK_FONT_REGULAR);
    id pstyle = msg0(msg0(C("NSMutableParagraphStyle"), "alloc"), "init");
    vmsg1_int(pstyle, "setAlignment:", AK_AlignCenter);
    vmsg1_uint(pstyle, "setLineBreakMode:", AK_LineTruncTail);

    id attrs = msg0(C("NSMutableDictionary"), "dictionary");
    ((void (*)(id, SEL, id, id))(void *)objc_msgSend)(attrs, S("setObject:forKey:"), font, ns_str("NSFont"));
    ((void (*)(id, SEL, id, id))(void *)objc_msgSend)(attrs, S("setObject:forKey:"), textCol, ns_str("NSColor"));
    ((void (*)(id, SEL, id, id))(void *)objc_msgSend)(attrs, S("setObject:forKey:"), pstyle, ns_str("NSParagraphStyle"));
    vmsg0(pstyle, "release");

    CGRect tr = CGRectMake(bounds.origin.x + 6.0, bounds.origin.y + (bounds.size.height - 16.0) * 0.5,
                           bounds.size.width - 12.0, 16.0);
    ((void (*)(id, SEL, CGRect, id))(void *)objc_msgSend)(ns_str(disp), S("drawInRect:withAttributes:"), tr, attrs);
}

static uint32_t ns_mods_to_carbon(unsigned long flags) {
    uint32_t m = 0;
    if (flags & AK_ModControl) m |= controlKey;
    if (flags & AK_ModOption)  m |= optionKey;
    if (flags & AK_ModShift)   m |= shiftKey;
    if (flags & AK_ModCommand) m |= cmdKey;
    return m;
}

static void apply_recorded_accel(const char *rule_id, const char *accel) {
    settings_lock();
    for (int i = 0; i < g_appSettings.shortcut_count; i++) {
        if (strcmp(g_appSettings.shortcuts[i].id, rule_id) == 0) {
            copy_str(g_appSettings.shortcuts[i].accelerator,
                     sizeof(g_appSettings.shortcuts[i].accelerator), accel);
            break;
        }
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    hotkeys_suspend(false);
    hotkeys_reload();
    for (int c = 0; c < g_uiCardCount && g_uiCards; c++) {
        if (strcmp(g_uiCards[c].rule_id, rule_id) == 0) {
            update_card_status_lbl(&g_uiCards[c]);
            break;
        }
    }
}

static void hkbox_dealloc_imp(id self, SEL _cmd) {
    (void)_cmd;
    HotkeyBoxState *st = hkbox_state(self);
    if (st) {
        if (st->is_recording) {
            st->is_recording = false;
            hotkeys_suspend(false);
        }
        free(st);
        hkbox_set_state(self, NULL);
    }
    struct objc_super sup = { self, (Class)objc_getClass("NSView") };
    ((void (*)(struct objc_super *, SEL))(void *)objc_msgSendSuper)(&sup, S("dealloc"));
}

static BOOL hkbox_handle_key_event(id wnd, id fr, id ev) {
    HotkeyBoxState *st = hkbox_state(fr);
    unsigned long etype = umsg0(ev, "type");
    if (!st || !st->is_recording) return NO;

    if (etype == AK_EventFlagsChanged) {
        unsigned long flags = umsg0(ev, "modifierFlags");
        st->preview_mods = ns_mods_to_carbon(flags);
        vmsg1_bool(fr, "setNeedsDisplay:", YES);
        return NO;
    }
    if (etype != AK_EventKeyDown) return NO;
    if (bmsg0(ev, "isARepeat")) return YES;

    uint16_t kc = (uint16_t)umsg0(ev, "keyCode");
    uint32_t mods = ns_mods_to_carbon(umsg0(ev, "modifierFlags"));

    if (mods == 0 && kc == kVK_Escape) {
        copy_str(st->accel, sizeof(st->accel), st->saved_accel);
        ((BOOL (*)(id, SEL, id))(void *)objc_msgSend)(wnd, S("makeFirstResponder:"), nil);
        return YES;
    }
    if (mods == 0 && (kc == kVK_Delete || kc == kVK_ForwardDelete)) {
        st->accel[0] = '\0';
        apply_recorded_accel(st->rule_id, "");
        ((BOOL (*)(id, SEL, id))(void *)objc_msgSend)(wnd, S("makeFirstResponder:"), nil);
        return YES;
    }

    char cand[128] = "";
    uint32_t pm = 0, pvk = 0;
    if (hotkeys_format_accel(kc, mods, cand, sizeof(cand)) &&
        hotkeys_parse_accelerator(cand, &pm, &pvk)) {
        copy_str(st->accel, sizeof(st->accel), cand);
        apply_recorded_accel(st->rule_id, cand);
        ((BOOL (*)(id, SEL, id))(void *)objc_msgSend)(wnd, S("makeFirstResponder:"), nil);
        return YES;
    }
    void (*beep)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "NSBeep");
    if (beep) beep();
    return YES;
}

/* Custom NSWindow subclass: intercepts key events & Cmd equivalents while HotkeyRecorderView has focus */
static void settings_wnd_send_event_imp(id self, SEL _cmd, id ev) {
    (void)_cmd;
    id fr = msg0(self, "firstResponder");
    Class hkCls = objc_getClass("M1DdcHotkeyView");
    if (ev && fr && hkCls && ((BOOL (*)(id, SEL, Class))(void *)objc_msgSend)(fr, S("isKindOfClass:"), hkCls)) {
        if (hkbox_handle_key_event(self, fr, ev)) return;
    }
    struct objc_super sup = { self, (Class)objc_getClass("NSWindow") };
    ((void (*)(struct objc_super *, SEL, id))(void *)objc_msgSendSuper)(&sup, S("sendEvent:"), ev);
}

static BOOL settings_wnd_key_equiv_imp(id self, SEL _cmd, id ev) {
    (void)_cmd;
    id fr = msg0(self, "firstResponder");
    Class hkCls = objc_getClass("M1DdcHotkeyView");
    if (ev && fr && hkCls && ((BOOL (*)(id, SEL, Class))(void *)objc_msgSend)(fr, S("isKindOfClass:"), hkCls)) {
        if (hkbox_handle_key_event(self, fr, ev)) return YES;
    }
    struct objc_super sup = { self, (Class)objc_getClass("NSWindow") };
    return ((BOOL (*)(struct objc_super *, SEL, id))(void *)objc_msgSendSuper)(&sup, S("performKeyEquivalent:"), ev);
}

/* Helper UI constructors */
static id make_label(const char *txt, CGRect r, double size, double weight, id color) {
    id tf = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", r);
    vmsg1_bool(tf, "setEditable:", NO);
    vmsg1_bool(tf, "setSelectable:", NO);
    vmsg1_bool(tf, "setBezeled:", NO);
    vmsg1_bool(tf, "setDrawsBackground:", NO);
    vmsg1_id(tf, "setStringValue:", ns_str(txt));
    id font = ((id (*)(id, SEL, double, double))(void *)objc_msgSend)(
        C("NSFont"), S("systemFontOfSize:weight:"), size, weight);
    vmsg1_id(tf, "setFont:", font);
    if (color) vmsg1_id(tf, "setTextColor:", color);
    id cell = msg0(tf, "cell");
    if (cell) vmsg1_uint(cell, "setLineBreakMode:", AK_LineTruncTail);
    return tf;
}

static id make_button(const char *title, CGRect r, long tag, const char *selName) {
    id btn = msg1_rect(msg0(C("NSButton"), "alloc"), "initWithFrame:", r);
    vmsg1_uint(btn, "setButtonType:", AK_BtnMomentaryLight);
    vmsg1_uint(btn, "setBezelStyle:", AK_BezelRounded);
    vmsg1_id(btn, "setTitle:", ns_str(title));
    vmsg1_int(btn, "setTag:", tag);
    vmsg1_id(btn, "setTarget:", g_uiTarget);
    vmsg1_sel(btn, "setAction:", S(selName));
    return btn;
}

static id make_checkbox(const char *title, CGRect r, long tag, bool checked, const char *selName) {
    id btn = msg1_rect(msg0(C("NSButton"), "alloc"), "initWithFrame:", r);
    vmsg1_uint(btn, "setButtonType:", AK_BtnSwitch);
    vmsg1_id(btn, "setTitle:", ns_str(title));
    vmsg1_int(btn, "setState:", checked ? AK_StateOn : AK_StateOff);
    vmsg1_int(btn, "setTag:", tag);
    vmsg1_id(btn, "setTarget:", g_uiTarget);
    vmsg1_sel(btn, "setAction:", S(selName));
    return btn;
}

static id make_popup(CGRect r, long tag, const char *selName) {
    id pop = ((id (*)(id, SEL, CGRect, BOOL))(void *)objc_msgSend)(
        msg0(C("NSPopUpButton"), "alloc"), S("initWithFrame:pullsDown:"), r, NO);
    vmsg1_int(pop, "setTag:", tag);
    vmsg1_id(pop, "setTarget:", g_uiTarget);
    vmsg1_sel(pop, "setAction:", S(selName));
    return pop;
}

static void update_card_status_lbl(const UiRuleCard *c) {
    if (!c || !c->statusLbl) return;
    settings_lock();
    int rIdx = -1;
    for (int i = 0; i < g_appSettings.shortcut_count; i++) {
        if (strcmp(g_appSettings.shortcuts[i].id, c->rule_id) == 0) { rIdx = i; break; }
    }
    BrightnessShortcutRule r = {0};
    bool found = (rIdx >= 0);
    if (found) r = g_appSettings.shortcuts[rIdx];
    settings_unlock();
    if (!found) return;

    const char *txt = "Not Set";
    id col = msg0(C("NSColor"), "secondaryLabelColor");
    if (!r.enabled) {
        txt = "Disabled";
    } else if (!r.accelerator[0]) {
        txt = "Not Set";
    } else if (!r.is_valid) {
        txt = "Invalid";
        col = msg0(C("NSColor"), "systemRedColor");
    } else if (r.is_registered && r.is_shared) {
        txt = "Active (Shared)";
        col = msg0(C("NSColor"), "systemBlueColor");
    } else if (r.is_registered) {
        txt = "Active";
        col = msg0(C("NSColor"), "systemGreenColor");
    } else {
        txt = "Conflict / In Use";
        col = msg0(C("NSColor"), "systemRedColor");
    }
    vmsg1_id(c->statusLbl, "setStringValue:", ns_str(txt));
    vmsg1_id(c->statusLbl, "setTextColor:", col);
}

static void clear_doc_view_children(void) {
    if (g_docView) {
        id subs = msg0(msg0(g_docView, "subviews"), "copy");
        unsigned long n = umsg0(subs, "count");
        for (unsigned long i = 0; i < n; i++) {
            id sv = ((id (*)(id, SEL, unsigned long))(void *)objc_msgSend)(subs, S("objectAtIndex:"), i);
            vmsg0(sv, "removeFromSuperview");
        }
        vmsg0(subs, "release");
    }
    g_uiMonCount = 0;
    g_uiCardCount = 0;
    g_uiPresetCount = 0;
    g_uiSchedCount = 0;
    g_uiTriggerCount = 0;
    g_uiMenuSliderCount = 0;
    g_uiCustomGammaCount = 0;
    memset(g_uiCustomGammaPreviews, 0, sizeof(g_uiCustomGammaPreviews));
    memset(g_uiCustomGammaNameBoxes, 0, sizeof(g_uiCustomGammaNameBoxes));
    memset(g_uiCustomGammaNameFields, 0, sizeof(g_uiCustomGammaNameFields));
    memset(g_uiCustomGammaValLabels, 0, sizeof(g_uiCustomGammaValLabels));
    g_uiClickPresetCount = 0;
    g_genLoginChk = nil;
    g_genWaitField = nil;
    g_genWaitStepper = nil;
    g_genStatusLbl = nil;
}

static void populate_target_popup_generic(id pop, char (*target_ids)[128], int *out_count,
                                        const KnownMonitorView *known, int knownCount,
                                        const char *desired_id) {
    if (!pop || !target_ids || !out_count) return;
    char selId[128] = "ALL";
    if (desired_id && *desired_id) {
        copy_str(selId, sizeof(selId), desired_id);
    } else {
        long prevSel = imsg0(pop, "indexOfSelectedItem");
        if (prevSel >= 0 && prevSel < *out_count) {
            copy_str(selId, sizeof(selId), target_ids[prevSel]);
        }
    }

    vmsg0(pop, "removeAllItems");
    *out_count = 0;
    vmsg1_id(pop, "addItemWithTitle:", ns_str("All Displays"));
    copy_str(target_ids[(*out_count)++], 128, "ALL");

    int newSel = (strcasecmp(selId, "ALL") == 0) ? 0 : -1;
    for (int m = 0; m < knownCount && *out_count < MAX_KNOWN_MONITORS + 1; m++) {
        char lbl[192];
        if (known[m].is_connected && known[m].is_inactive_input) {
            snprintf(lbl, sizeof(lbl), "%s (Other Input)", known[m].display_name);
        } else if (known[m].is_connected) {
            copy_str(lbl, sizeof(lbl), known[m].display_name);
        } else {
            snprintf(lbl, sizeof(lbl), "%s (Offline)", known[m].display_name);
        }
        vmsg1_id(pop, "addItemWithTitle:", ns_str(lbl));
        copy_str(target_ids[*out_count], 128, known[m].hardware_id);
        if (newSel < 0 && strcasecmp(selId, known[m].hardware_id) == 0) newSel = *out_count;
        (*out_count)++;
    }
    if (newSel < 0 && selId[0] && strcasecmp(selId, "ALL") != 0) {
        char unk[192];
        snprintf(unk, sizeof(unk), "Disconnected (%s)", selId);
        vmsg1_id(pop, "addItemWithTitle:", ns_str(unk));
        copy_str(target_ids[*out_count], 128, selId);
        newSel = (*out_count)++;
    }
    vmsg1_int(pop, "selectItemAtIndex:", (newSel >= 0) ? newSel : 0);
}

static void populate_target_popup_for_card(UiRuleCard *cc, const KnownMonitorView *known, int knownCount, const char *desired_id) {
    if (!cc) return;
    populate_target_popup_generic(cc->targetPop, cc->target_ids, &cc->target_count, known, knownCount, desired_id);
}

static void sync_target_popups_in_place(void) {
    KnownMonitorView known[MAX_KNOWN_MONITORS];
    int knownCount = brightness_get_known_monitors(known, MAX_KNOWN_MONITORS);
    for (int c = 0; c < g_uiCardCount && g_uiCards; c++) {
        populate_target_popup_for_card(&g_uiCards[c], known, knownCount, NULL);
    }
}

static void rebuild_displays_hotkeys_page(double pageW, double *outH) {
    double padX = 20.0;
    double y = 16.0;
    double colW = pageW - padX * 2.0;
    if (colW < 560.0) colW = 560.0;

    settings_lock();
    AppSettings snap = g_appSettings;
    settings_unlock();

    KnownMonitorView known[MAX_KNOWN_MONITORS];
    int knownCount = brightness_get_known_monitors(known, MAX_KNOWN_MONITORS);

    /* Monitors section header + Unit selector + Refresh button */
    id hdr1 = make_label("Monitors & Nicknames", CGRectMake(padX, y, 210, 22), 15.0, AK_FONT_SEMIBOLD,
                         msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", hdr1);
    vmsg0(hdr1, "release");

    id refBtn = make_button("Refresh Displays", CGRectMake(padX + colW - 134, y - 3, 134, 26), 101, "onRefreshClicked:");
    vmsg1_uint(refBtn, "setAutoresizingMask:", AK_ViewMinXMargin);
    vmsg1_id(g_docView, "addSubview:", refBtn);
    vmsg0(refBtn, "release");
    y += 24.0;

    id sub1 = make_label("Shortcuts stay bound to physical monitor IDs even when tandem displays are unplugged.",
                         CGRectMake(padX, y, colW, 18), 11.5, AK_FONT_REGULAR,
                         msg0(C("NSColor"), "secondaryLabelColor"));
    vmsg1_id(g_docView, "addSubview:", sub1);
    vmsg0(sub1, "release");
    y += 24.0;

    if (knownCount == 0) {
        id empBox = msg1_rect(msg0(C("NSBox"), "alloc"), "initWithFrame:", CGRectMake(padX, y, colW, 54));
        vmsg1_uint(empBox, "setBoxType:", AK_BoxCustom);
        vmsg1_uint(empBox, "setTitlePosition:", AK_NoTitle);
        vmsg1_dbl(empBox, "setCornerRadius:", 8.0);
        vmsg1_id(empBox, "setBorderColor:", msg0(C("NSColor"), "separatorColor"));
        vmsg1_id(empBox, "setFillColor:", msg0(C("NSColor"), "controlBackgroundColor"));
        id empLbl = make_label("No DDC/CI or built-in displays detected. Ensure DDC/CI is enabled in your monitor's OSD menu.",
                               CGRectMake(14, 17, colW - 28, 20), 12.0, AK_FONT_REGULAR,
                               msg0(C("NSColor"), "secondaryLabelColor"));
        vmsg1_id(empBox, "addSubview:", empLbl);
        vmsg0(empLbl, "release");
        vmsg1_id(g_docView, "addSubview:", empBox);
        vmsg0(empBox, "release");
        y += 64.0;
    } else {
        for (int i = 0; i < knownCount && i < MAX_KNOWN_MONITORS; i++) {
            const KnownMonitorView *m = &known[i];
            UiMonRow *row = &g_uiMonRows[g_uiMonCount++];
            memset(row, 0, sizeof(*row));
            copy_str(row->hardware_id, sizeof(row->hardware_id), m->hardware_id);
            row->is_connected = m->is_connected;

            id card = msg1_rect(msg0(C("NSBox"), "alloc"), "initWithFrame:", CGRectMake(padX, y, colW, 56));
            vmsg1_uint(card, "setBoxType:", AK_BoxCustom);
            vmsg1_uint(card, "setTitlePosition:", AK_NoTitle);
            vmsg1_dbl(card, "setCornerRadius:", 8.0);
            vmsg1_dbl(card, "setBorderWidth:", 1.0);
            vmsg1_id(card, "setBorderColor:", msg0(C("NSColor"), "separatorColor"));
            vmsg1_id(card, "setFillColor:", msg0(C("NSColor"), "controlBackgroundColor"));
            vmsg1_uint(card, "setAutoresizingMask:", AK_ViewWidthSizable);

            id nameLbl = make_label(m->system_model_name, CGRectMake(12, 9, 220, 18), 13.0, AK_FONT_SEMIBOLD,
                                    msg0(C("NSColor"), m->is_connected ? "labelColor" : "secondaryLabelColor"));
            vmsg1_id(card, "addSubview:", nameLbl);
            vmsg0(nameLbl, "release");

            char subBuf[192];
            if (m->is_connected && m->is_inactive_input) {
                snprintf(subBuf, sizeof(subBuf), "%s • Other Input", m->device_name);
            } else if (m->is_connected) {
                copy_str(subBuf, sizeof(subBuf), m->device_name);
            } else {
                snprintf(subBuf, sizeof(subBuf), "%s • Offline", m->is_internal ? "Built-in" : "Unplugged");
            }
            id subLbl = make_label(subBuf, CGRectMake(12, 29, 220, 16), 11.0, AK_FONT_REGULAR,
                                   msg0(C("NSColor"), "secondaryLabelColor"));
            vmsg1_id(card, "addSubview:", subLbl);
            vmsg0(subLbl, "release");

            if (!m->is_internal) {
                row->nickField = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", CGRectMake(242, 16, 150, 24));
                vmsg1_bool(row->nickField, "setEditable:", YES);
                vmsg1_bool(row->nickField, "setBezeled:", YES);
                vmsg1_bool(row->nickField, "setDrawsBackground:", YES);
                vmsg1_id(row->nickField, "setPlaceholderString:", ns_str("Nickname"));
                vmsg1_id(row->nickField, "setStringValue:", ns_str(m->nickname));
                vmsg1_int(row->nickField, "setTag:", TAG_MON_NICK_BASE + i);
                vmsg1_id(row->nickField, "setDelegate:", g_uiTarget);
                vmsg1_id(card, "addSubview:", row->nickField);
                vmsg0(row->nickField, "release");
            }

            double ctrlX = m->is_internal ? 242.0 : 406.0;
            if (m->is_connected) {
                double slW = colW - (ctrlX + 64.0);
                if (slW < 110.0) slW = 110.0;
                row->slider = msg1_rect(msg0(C("NSSlider"), "alloc"), "initWithFrame:", CGRectMake(ctrlX, 18, slW, 20));
                vmsg1_dbl(row->slider, "setMinValue:", 0.0);
                vmsg1_dbl(row->slider, "setMaxValue:", 100.0);
                vmsg1_int(row->slider, "setIntegerValue:", m->current_brightness);
                vmsg1_bool(row->slider, "setContinuous:", YES);
                vmsg1_int(row->slider, "setTag:", TAG_MON_SLIDER_BASE + i);
                vmsg1_id(row->slider, "setTarget:", g_uiTarget);
                vmsg1_sel(row->slider, "setAction:", S("onMonitorSliderChanged:"));
                if (m->ddc_unavailable) {
                    const char *errMsg = m->ddc_error[0] ? m->ddc_error : "DDC/CI is not available for this display.";
                    vmsg1_bool(row->slider, "setEnabled:", NO);
                    vmsg1_id(row->slider, "setToolTip:", ns_str(errMsg));
                    vmsg1_id(card, "setToolTip:", ns_str(errMsg));
                }
                vmsg1_uint(row->slider, "setAutoresizingMask:", AK_ViewWidthSizable);
                vmsg1_id(card, "addSubview:", row->slider);
                vmsg0(row->slider, "release");

                char vbuf[24];
                if (m->ddc_unavailable) {
                    copy_str(vbuf, sizeof(vbuf), "N/A");
                } else {
                    snprintf(vbuf, sizeof(vbuf), "%d", m->current_brightness);
                }
                row->valLabel = make_label(vbuf, CGRectMake(colW - 60, 19, 50, 18), 12.0, AK_FONT_MEDIUM,
                                           msg0(C("NSColor"), m->ddc_unavailable ? "secondaryLabelColor" : "labelColor"));
                vmsg1_int(row->valLabel, "setAlignment:", AK_AlignRight);
                vmsg1_uint(row->valLabel, "setAutoresizingMask:", AK_ViewMinXMargin);
                vmsg1_id(card, "addSubview:", row->valLabel);
                vmsg0(row->valLabel, "release");
            } else {
                id offLbl = make_label("Offline", CGRectMake(m->is_internal ? 242.0 : 408.0, 19, 70, 18),
                                       11.5, AK_FONT_REGULAR, msg0(C("NSColor"), "secondaryLabelColor"));
                vmsg1_id(card, "addSubview:", offLbl);
                vmsg0(offLbl, "release");

                id remBtn = make_button("Forget", CGRectMake(colW - 88, 14, 76, 26), TAG_MON_REMOVE_BASE + i,
                                        "onRemoveOfflineMonitor:");
                vmsg1_uint(remBtn, "setAutoresizingMask:", AK_ViewMinXMargin);
                vmsg1_id(card, "addSubview:", remBtn);
                vmsg0(remBtn, "release");
            }

            vmsg1_id(g_docView, "addSubview:", card);
            vmsg0(card, "release");
            y += 64.0;
        }
    }

    y += 10.0;
    id hdr2 = make_label("Keyboard Shortcuts", CGRectMake(padX, y, 240, 22), 15.0, AK_FONT_SEMIBOLD,
                         msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", hdr2);
    vmsg0(hdr2, "release");

    id addBtn = make_button("+ Add Hotkey", CGRectMake(padX + colW - 122, y - 3, 122, 26), 102, "onAddHotkeyClicked:");
    vmsg1_uint(addBtn, "setAutoresizingMask:", AK_ViewMinXMargin);
    vmsg1_id(g_docView, "addSubview:", addBtn);
    vmsg0(addBtn, "release");
    y += 24.0;

    id sub2 = make_label("Map one or multiple global shortcuts per monitor (Brightness, Contrast, Volume, Mute, Power Mode, Input).",
                         CGRectMake(padX, y, colW, 18), 11.5, AK_FONT_REGULAR,
                         msg0(C("NSColor"), "secondaryLabelColor"));
    vmsg1_id(g_docView, "addSubview:", sub2);
    vmsg0(sub2, "release");
    y += 24.0;

    if (snap.shortcut_count == 0) {
        id empLbl = make_label("No shortcuts configured yet. Click '+ Add Hotkey' to map a display shortcut.",
                               CGRectMake(padX, y, colW, 22), 12.0, AK_FONT_REGULAR,
                               msg0(C("NSColor"), "secondaryLabelColor"));
        vmsg1_id(g_docView, "addSubview:", empLbl);
        vmsg0(empLbl, "release");
        y += 32.0;
    } else {
        Class hkCls = objc_getClass("M1DdcHotkeyView");
        for (int i = 0; i < snap.shortcut_count && i < MAX_SHORTCUT_RULES; i++) {
            const BrightnessShortcutRule *r = &snap.shortcuts[i];
            UiRuleCard *cc = &g_uiCards[g_uiCardCount++];
            memset(cc, 0, sizeof(*cc));
            copy_str(cc->rule_id, sizeof(cc->rule_id), r->id);
            cc->rule_index = i;

            double cardH = 112.0;
            id card = msg1_rect(msg0(C("NSBox"), "alloc"), "initWithFrame:", CGRectMake(padX, y, colW, cardH));
            vmsg1_uint(card, "setBoxType:", AK_BoxCustom);
            vmsg1_uint(card, "setTitlePosition:", AK_NoTitle);
            vmsg1_dbl(card, "setCornerRadius:", 8.0);
            vmsg1_dbl(card, "setBorderWidth:", 1.0);
            vmsg1_id(card, "setBorderColor:", msg0(C("NSColor"), "separatorColor"));
            vmsg1_id(card, "setFillColor:", msg0(C("NSColor"), "controlBackgroundColor"));
            vmsg1_uint(card, "setAutoresizingMask:", AK_ViewWidthSizable);
            cc->box = card;

            /* Row 1: Hotkey recorder, Clear, Enabled, Status, Delete */
            double r1y = 10.0;
            cc->recorder = msg1_rect(msg0((id)hkCls, "alloc"), "initWithFrame:", CGRectMake(12, r1y, 180, 26));
            HotkeyBoxState *st = (HotkeyBoxState *)calloc(1, sizeof(HotkeyBoxState));
            if (st) {
                copy_str(st->rule_id, sizeof(st->rule_id), r->id);
                copy_str(st->accel, sizeof(st->accel), r->accelerator);
                hkbox_set_state(cc->recorder, st);
            }
            vmsg1_id(card, "addSubview:", cc->recorder);
            vmsg0(cc->recorder, "release");

            id clrBtn = make_button("Clear", CGRectMake(200, r1y + 1, 58, 24), TAG_HK_CLEAR_BASE + i, "onClearHotkey:");
            vmsg1_id(card, "addSubview:", clrBtn);
            vmsg0(clrBtn, "release");

            cc->enableChk = make_checkbox("Enabled", CGRectMake(268, r1y + 3, 74, 20), TAG_HK_ENABLE_BASE + i,
                                          r->enabled, "onToggleRuleEnabled:");
            vmsg1_id(card, "addSubview:", cc->enableChk);
            vmsg0(cc->enableChk, "release");

            cc->statusLbl = make_label("", CGRectMake(350, r1y + 5, colW - 436, 17), 11.5, AK_FONT_SEMIBOLD,
                                       msg0(C("NSColor"), "secondaryLabelColor"));
            vmsg1_id(card, "addSubview:", cc->statusLbl);
            vmsg0(cc->statusLbl, "release");
            update_card_status_lbl(cc);

            id delBtn = make_button("Delete", CGRectMake(colW - 80, r1y + 1, 68, 24), TAG_HK_DELETE_BASE + i,
                                    "onDeleteHotkey:");
            vmsg1_id(card, "addSubview:", delBtn);
            vmsg0(delBtn, "release");

            /* Row 2: Control & Target Display */
            double r2y = 43.0;
            id cLbl = make_label("Control:", CGRectMake(12, r2y + 4, 54, 17), 11.5, AK_FONT_REGULAR,
                                 msg0(C("NSColor"), "secondaryLabelColor"));
            vmsg1_id(card, "addSubview:", cLbl);
            vmsg0(cLbl, "release");

            cc->featurePop = make_popup(CGRectMake(68, r2y, 146, 25), TAG_HK_FEATURE_BASE + i, "onRuleFeatureChanged:");
            vmsg1_id(cc->featurePop, "addItemWithTitle:", ns_str("Brightness"));
            vmsg1_id(cc->featurePop, "addItemWithTitle:", ns_str("Contrast"));
            vmsg1_id(cc->featurePop, "addItemWithTitle:", ns_str("Speaker Volume"));
            vmsg1_id(cc->featurePop, "addItemWithTitle:", ns_str("Power Mode"));
            vmsg1_id(cc->featurePop, "addItemWithTitle:", ns_str("Mute"));
            vmsg1_id(cc->featurePop, "addItemWithTitle:", ns_str("Input Source"));
            vmsg1_id(cc->featurePop, "addItemWithTitle:", ns_str("Red Gain"));
            vmsg1_id(cc->featurePop, "addItemWithTitle:", ns_str("Green Gain"));
            vmsg1_id(cc->featurePop, "addItemWithTitle:", ns_str("Blue Gain"));
            int fIdx = (int)r->feature;
            if (fIdx < 0 || fIdx > 8) fIdx = 0;
            vmsg1_int(cc->featurePop, "selectItemAtIndex:", fIdx);
            vmsg1_id(card, "addSubview:", cc->featurePop);
            vmsg0(cc->featurePop, "release");

            id tLbl = make_label("Monitor:", CGRectMake(226, r2y + 4, 54, 17), 11.5, AK_FONT_REGULAR,
                                 msg0(C("NSColor"), "secondaryLabelColor"));
            vmsg1_id(card, "addSubview:", tLbl);
            vmsg0(tLbl, "release");

            cc->targetPop = make_popup(CGRectMake(282, r2y, colW - 294, 25), TAG_HK_TARGET_BASE + i, "onRuleTargetChanged:");
            vmsg1_id(card, "addSubview:", cc->targetPop);
            vmsg0(cc->targetPop, "release");

            /* Row 3: Action + Amount/Mode/Preset */
            double r3y = 75.0;
            id aLbl = make_label("Action:", CGRectMake(12, r3y + 4, 54, 17), 11.5, AK_FONT_REGULAR,
                                 msg0(C("NSColor"), "secondaryLabelColor"));
            vmsg1_id(card, "addSubview:", aLbl);
            vmsg0(aLbl, "release");

            if (r->feature == DDC_FEATURE_POWER_MODE) {
                cc->actionPop = make_popup(CGRectMake(68, r3y, 146, 25), TAG_HK_ACTION_BASE + i, "onRuleActionChanged:");
                vmsg1_id(cc->actionPop, "addItemWithTitle:", ns_str("Set to (=)"));
                vmsg1_id(cc->actionPop, "addItemWithTitle:", ns_str("Toggle (On/Off)"));
                int ps = (r->action == SHORTCUT_TOGGLE) ? 1 : 0;
                vmsg1_int(cc->actionPop, "selectItemAtIndex:", ps);
                vmsg1_id(card, "addSubview:", cc->actionPop);
                vmsg0(cc->actionPop, "release");

                id mLbl = make_label("Mode:", CGRectMake(226, r3y + 4, 54, 17), 11.5, AK_FONT_REGULAR,
                                     msg0(C("NSColor"), "secondaryLabelColor"));
                vmsg1_id(card, "addSubview:", mLbl);
                vmsg0(mLbl, "release");

                cc->powerPop = make_popup(CGRectMake(282, r3y, 180, 25), TAG_HK_POWER_BASE + i, "onRulePowerChanged:");
                vmsg1_id(cc->powerPop, "addItemWithTitle:", ns_str("On (0x01)"));
                vmsg1_id(cc->powerPop, "addItemWithTitle:", ns_str("Standby (0x02)"));
                vmsg1_id(cc->powerPop, "addItemWithTitle:", ns_str("Suspend (0x03)"));
                vmsg1_id(cc->powerPop, "addItemWithTitle:", ns_str("Off / DPMS (0x04)"));
                vmsg1_id(cc->powerPop, "addItemWithTitle:", ns_str("Hard Off (0x05)"));
                int pm = (r->value >= 1 && r->value <= 5) ? (r->value - 1) : 3;
                vmsg1_int(cc->powerPop, "selectItemAtIndex:", pm);
                vmsg1_bool(cc->powerPop, "setEnabled:", ps == 0);
                vmsg1_id(card, "addSubview:", cc->powerPop);
                vmsg0(cc->powerPop, "release");
            } else if (r->feature == DDC_FEATURE_MUTE) {
                cc->actionPop = make_popup(CGRectMake(68, r3y, 146, 25), TAG_HK_ACTION_BASE + i, "onRuleActionChanged:");
                vmsg1_id(cc->actionPop, "addItemWithTitle:", ns_str("Toggle (Mute)"));
                vmsg1_id(cc->actionPop, "addItemWithTitle:", ns_str("Set to (=)"));
                int ms = (r->action == SHORTCUT_SET_TO) ? 1 : 0;
                vmsg1_int(cc->actionPop, "selectItemAtIndex:", ms);
                vmsg1_id(card, "addSubview:", cc->actionPop);
                vmsg0(cc->actionPop, "release");

                id sLbl = make_label("State:", CGRectMake(226, r3y + 4, 54, 17), 11.5, AK_FONT_REGULAR,
                                     msg0(C("NSColor"), "secondaryLabelColor"));
                vmsg1_id(card, "addSubview:", sLbl);
                vmsg0(sLbl, "release");

                cc->mutePop = make_popup(CGRectMake(282, r3y, 140, 25), TAG_HK_MUTE_BASE + i, "onRuleMuteChanged:");
                vmsg1_id(cc->mutePop, "addItemWithTitle:", ns_str("Mute (1)"));
                vmsg1_id(cc->mutePop, "addItemWithTitle:", ns_str("Unmute (2)"));
                vmsg1_int(cc->mutePop, "selectItemAtIndex:", (r->value == 2) ? 1 : 0);
                vmsg1_bool(cc->mutePop, "setEnabled:", ms == 1);
                vmsg1_id(card, "addSubview:", cc->mutePop);
                vmsg0(cc->mutePop, "release");
            } else if (r->feature == DDC_FEATURE_INPUT) {
                cc->actionPop = make_popup(CGRectMake(68, r3y, 146, 25), TAG_HK_ACTION_BASE + i, "onRuleActionChanged:");
                vmsg1_id(cc->actionPop, "addItemWithTitle:", ns_str("Set Input (=)"));
                vmsg1_int(cc->actionPop, "selectItemAtIndex:", 0);
                vmsg1_bool(cc->actionPop, "setEnabled:", NO);
                vmsg1_id(card, "addSubview:", cc->actionPop);
                vmsg0(cc->actionPop, "release");

                id vLbl = make_label("Code:", CGRectMake(226, r3y + 4, 42, 17), 11.5, AK_FONT_REGULAR,
                                     msg0(C("NSColor"), "secondaryLabelColor"));
                vmsg1_id(card, "addSubview:", vLbl);
                vmsg0(vLbl, "release");

                char vstr[16];
                snprintf(vstr, sizeof(vstr), "%d", r->value);
                cc->valField = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", CGRectMake(270, r3y + 1, 58, 23));
                vmsg1_bool(cc->valField, "setEditable:", YES);
                vmsg1_bool(cc->valField, "setBezeled:", YES);
                vmsg1_bool(cc->valField, "setDrawsBackground:", YES);
                vmsg1_id(cc->valField, "setStringValue:", ns_str(vstr));
                vmsg1_int(cc->valField, "setAlignment:", AK_AlignRight);
                vmsg1_int(cc->valField, "setTag:", TAG_HK_VAL_BASE + i);
                vmsg1_id(cc->valField, "setDelegate:", g_uiTarget);
                vmsg1_id(card, "addSubview:", cc->valField);
                vmsg0(cc->valField, "release");

                cc->inputPresetPop = make_popup(CGRectMake(336, r3y, 175, 25), TAG_HK_INPUT_PRE_BASE + i, "onRuleInputPreset:");
                vmsg1_id(cc->inputPresetPop, "addItemWithTitle:", ns_str("Presets..."));
                vmsg1_id(cc->inputPresetPop, "addItemWithTitle:", ns_str("DisplayPort 1 (15)"));
                vmsg1_id(cc->inputPresetPop, "addItemWithTitle:", ns_str("DisplayPort 2 (16)"));
                vmsg1_id(cc->inputPresetPop, "addItemWithTitle:", ns_str("HDMI 1 (17)"));
                vmsg1_id(cc->inputPresetPop, "addItemWithTitle:", ns_str("HDMI 2 (18)"));
                vmsg1_id(cc->inputPresetPop, "addItemWithTitle:", ns_str("USB-C (27)"));
                vmsg1_int(cc->inputPresetPop, "selectItemAtIndex:", 0);
                vmsg1_id(card, "addSubview:", cc->inputPresetPop);
                vmsg0(cc->inputPresetPop, "release");
            } else {
                cc->actionPop = make_popup(CGRectMake(68, r3y, 146, 25), TAG_HK_ACTION_BASE + i, "onRuleActionChanged:");
                vmsg1_id(cc->actionPop, "addItemWithTitle:", ns_str("Increase (+)"));
                vmsg1_id(cc->actionPop, "addItemWithTitle:", ns_str("Decrease (-)"));
                vmsg1_id(cc->actionPop, "addItemWithTitle:", ns_str("Set to (=)"));
                int asel = (int)r->action;
                if (asel < 0 || asel > 2) asel = 0;
                vmsg1_int(cc->actionPop, "selectItemAtIndex:", asel);
                vmsg1_id(card, "addSubview:", cc->actionPop);
                vmsg0(cc->actionPop, "release");

                id vLbl = make_label("Amount:", CGRectMake(226, r3y + 4, 54, 17), 11.5, AK_FONT_REGULAR,
                                     msg0(C("NSColor"), "secondaryLabelColor"));
                vmsg1_id(card, "addSubview:", vLbl);
                vmsg0(vLbl, "release");

                char vstr[16];
                snprintf(vstr, sizeof(vstr), "%d", r->value);
                cc->valField = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", CGRectMake(282, r3y + 1, 54, 23));
                vmsg1_bool(cc->valField, "setEditable:", YES);
                vmsg1_bool(cc->valField, "setBezeled:", YES);
                vmsg1_bool(cc->valField, "setDrawsBackground:", YES);
                vmsg1_id(cc->valField, "setStringValue:", ns_str(vstr));
                vmsg1_int(cc->valField, "setAlignment:", AK_AlignRight);
                vmsg1_int(cc->valField, "setTag:", TAG_HK_VAL_BASE + i);
                vmsg1_id(cc->valField, "setDelegate:", g_uiTarget);
                vmsg1_id(card, "addSubview:", cc->valField);
                vmsg0(cc->valField, "release");

                cc->stepper = msg1_rect(msg0(C("NSStepper"), "alloc"), "initWithFrame:", CGRectMake(340, r3y + 1, 19, 23));
                vmsg1_dbl(cc->stepper, "setMinValue:", (r->action == SHORTCUT_SET_TO) ? 0.0 : 1.0);
                vmsg1_dbl(cc->stepper, "setMaxValue:", 100.0);
                vmsg1_dbl(cc->stepper, "setIncrement:", 1.0);
                vmsg1_bool(cc->stepper, "setValueWraps:", NO);
                vmsg1_int(cc->stepper, "setIntegerValue:", r->value);
                vmsg1_int(cc->stepper, "setTag:", TAG_HK_STEPPER_BASE + i);
                vmsg1_id(cc->stepper, "setTarget:", g_uiTarget);
                vmsg1_sel(cc->stepper, "setAction:", S("onRuleStepperChanged:"));
                vmsg1_id(card, "addSubview:", cc->stepper);
                vmsg0(cc->stepper, "release");

                cc->unitPop = make_popup(CGRectMake(366, r3y, 70, 25), TAG_HK_UNIT_BASE + i, "onRuleUnitChanged:");
                vmsg1_id(cc->unitPop, "addItemWithTitle:", ns_str("%"));
                vmsg1_id(cc->unitPop, "addItemWithTitle:", ns_str("pts"));
                vmsg1_int(cc->unitPop, "selectItemAtIndex:", (strcmp(r->unit, "pts") == 0) ? 1 : 0);
                vmsg1_id(card, "addSubview:", cc->unitPop);
                vmsg0(cc->unitPop, "release");
            }

            vmsg1_id(g_docView, "addSubview:", card);
            vmsg0(card, "release");
            y += cardH + 10.0;
        }
        /* Populate target popups preserving each rule's stored target_monitor_id (even offline/forgotten) */
        for (int c = 0; c < g_uiCardCount; c++) {
            populate_target_popup_for_card(&g_uiCards[c], known, knownCount, snap.shortcuts[c].target_monitor_id);
        }
    }

    *outH = y + 16.0;
}

static void rebuild_export_page(double pageW, double *outH) {
    double padX = 20.0;
    double y = 18.0;
    double colW = pageW - padX * 2.0;

    id h2 = make_label("Preferences Backup (JSON)", CGRectMake(padX, y, colW, 22), 15.0, AK_FONT_SEMIBOLD,
                       msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", h2);
    vmsg0(h2, "release");
    y += 28.0;

    id expBtn = make_button("Export Preferences...", CGRectMake(padX, y, 165, 28), 301, "onExportClicked:");
    vmsg1_id(g_docView, "addSubview:", expBtn);
    vmsg0(expBtn, "release");

    id impBtn = make_button("Import Preferences...", CGRectMake(padX + 178, y, 165, 28), 302, "onImportClicked:");
    vmsg1_id(g_docView, "addSubview:", impBtn);
    vmsg0(impBtn, "release");

    id rstBtn = make_button("Reset to Defaults", CGRectMake(padX + 356, y, 145, 28), 303, "onResetClicked:");
    vmsg1_id(g_docView, "addSubview:", rstBtn);
    vmsg0(rstBtn, "release");
    y += 36.0;

    g_genStatusLbl = make_label("Settings automatically persist across monitor unplugs.",
                                CGRectMake(padX, y, colW, 20), 11.5, AK_FONT_REGULAR,
                                msg0(C("NSColor"), "secondaryLabelColor"));
    vmsg1_id(g_docView, "addSubview:", g_genStatusLbl);
    vmsg0(g_genStatusLbl, "release");
    y += 32.0;

    char cfgPath[1024];
    settings_get_path(cfgPath, sizeof(cfgPath));
    id pLbl = make_label("Active configuration file:", CGRectMake(padX, y, colW, 18), 12.0, AK_FONT_MEDIUM,
                         msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", pLbl);
    vmsg0(pLbl, "release");
    y += 22.0;

    id pField = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", CGRectMake(padX, y, colW - 150, 23));
    vmsg1_bool(pField, "setEditable:", NO);
    vmsg1_bool(pField, "setSelectable:", YES);
    vmsg1_bool(pField, "setBezeled:", YES);
    vmsg1_bool(pField, "setDrawsBackground:", YES);
    vmsg1_id(pField, "setStringValue:", ns_str(cfgPath));
    vmsg1_id(g_docView, "addSubview:", pField);
    vmsg0(pField, "release");

    id openBtn = make_button("Show in Finder", CGRectMake(padX + colW - 138, y - 1, 138, 25), 304, "onOpenFolderClicked:");
    vmsg1_id(g_docView, "addSubview:", openBtn);
    vmsg0(openBtn, "release");
    y += 42.0;

    *outH = y;
}

static void add_gamma_popup_items(id pop, const char *prefix_label, bool include_normal, const AppSettings *snap) {
    if (prefix_label) vmsg1_id(pop, "addItemWithTitle:", ns_str(prefix_label));
    int start = include_normal ? 0 : 1;
    for (int fm = start; fm < GAMMA_FILTER_COUNT; fm++) {
        vmsg1_id(pop, "addItemWithTitle:", ns_str(gamma_filter_name(fm)));
    }
    if (snap) {
        for (int c = 0; c < snap->custom_gamma_count; c++) {
            const char *nm = snap->custom_gammas[c].name[0] ? snap->custom_gammas[c].name : "Custom Filter";
            vmsg1_id(pop, "addItemWithTitle:", ns_str(nm));
        }
    }
}

static int gamma_mode_from_popup_idx(int sel, bool has_prefix, bool include_normal, const AppSettings *snap) {
    int idx = sel;
    if (has_prefix) {
        if (idx <= 0) return include_normal ? -1 : 0; /* -1=Unchanged, 0=Last Used */
        idx--;
    }
    int start = include_normal ? 0 : 1;
    int builtin_count = GAMMA_FILTER_COUNT - start;
    if (idx < builtin_count) return start + idx;
    int cidx = idx - builtin_count;
    if (snap && cidx >= 0 && cidx < snap->custom_gamma_count) return GAMMA_FILTER_CUSTOM_BASE + cidx;
    return include_normal ? -1 : 0;
}

static int popup_idx_from_gamma_mode(int mode, bool has_prefix, bool include_normal, const AppSettings *snap) {
    int base = has_prefix ? 1 : 0;
    int start = include_normal ? 0 : 1;
    if (has_prefix && (mode < 0 || (!include_normal && mode == 0))) return 0;
    if (mode >= start && mode < GAMMA_FILTER_COUNT) return base + (mode - start);
    if (mode >= GAMMA_FILTER_CUSTOM_BASE && snap) {
        int cidx = mode - GAMMA_FILTER_CUSTOM_BASE;
        if (cidx >= 0 && cidx < snap->custom_gamma_count) return base + (GAMMA_FILTER_COUNT - start) + cidx;
    }
    return 0;
}

static int feature_to_slider_pop_idx(int feat) {
    switch (feat) {
        case DDC_FEATURE_CONTRAST:  return 1;
        case DDC_FEATURE_VOLUME:    return 2;
        case DDC_FEATURE_RED:       return 3;
        case DDC_FEATURE_GREEN:     return 4;
        case DDC_FEATURE_BLUE:      return 5;
        case DDC_FEATURE_GAMMA_DIM: return 6;
        default:                    return 0;
    }
}

static int slider_pop_idx_to_feature(int idx) {
    static const int feats[] = {
        DDC_FEATURE_BRIGHTNESS, DDC_FEATURE_CONTRAST, DDC_FEATURE_VOLUME,
        DDC_FEATURE_RED, DDC_FEATURE_GREEN, DDC_FEATURE_BLUE, DDC_FEATURE_GAMMA_DIM
    };
    if (idx < 0 || idx > 6) return DDC_FEATURE_BRIGHTNESS;
    return feats[idx];
}

static const char *feature_short_name(int feat) {
    switch (feat) {
        case DDC_FEATURE_CONTRAST:  return "Contrast";
        case DDC_FEATURE_VOLUME:    return "Volume";
        case DDC_FEATURE_RED:       return "Red Gain";
        case DDC_FEATURE_GREEN:     return "Green Gain";
        case DDC_FEATURE_BLUE:      return "Blue Gain";
        case DDC_FEATURE_GAMMA_DIM: return "Software Dim";
        default:                    return "Brightness";
    }
}

static void rebuild_sliders_filters_page(double pageW, double *outH) {
    double padX = 20.0;
    double y = 16.0;
    double colW = pageW - padX * 2.0;
    if (colW < 560.0) colW = 560.0;

    settings_lock();
    AppSettings snap = g_appSettings;
    settings_unlock();

    KnownMonitorView known[MAX_KNOWN_MONITORS];
    int knownCount = brightness_get_known_monitors(known, MAX_KNOWN_MONITORS);

    /* Section 1: Menu Bar Sliders */
    id h1 = make_label("Menu Bar Sliders", CGRectMake(padX, y, 260, 22), 15.0, AK_FONT_SEMIBOLD,
                       msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", h1);
    vmsg0(h1, "release");

    id addSlBtn = make_button("+ Add Slider", CGRectMake(padX + colW - 266, y - 3, 122, 26), 601, "onAddMenuSliderClicked:");
    vmsg1_uint(addSlBtn, "setAutoresizingMask:", AK_ViewMinXMargin);
    vmsg1_id(g_docView, "addSubview:", addSlBtn);
    vmsg0(addSlBtn, "release");

    id refBtn = make_button("Refresh Displays", CGRectMake(padX + colW - 134, y - 3, 134, 26), 101, "onRefreshClicked:");
    vmsg1_uint(refBtn, "setAutoresizingMask:", AK_ViewMinXMargin);
    vmsg1_id(g_docView, "addSubview:", refBtn);
    vmsg0(refBtn, "release");
    y += 26.0;

    id defChk = make_checkbox("Include default Brightness slider for each connected display",
                              CGRectMake(padX, y, colW, 20), TAG_SL_DEFAULT_CHK,
                              snap.show_default_brightness_sliders, "onDefaultBriSlidersChanged:");
    vmsg1_id(g_docView, "addSubview:", defChk);
    vmsg0(defChk, "release");
    y += 26.0;

    if (snap.menu_slider_count == 0) {
        id emp = make_label("No custom sliders added. Click '+ Add Slider' to add Contrast, Volume, RGB, Software Dim, or extra sliders per monitor.",
                            CGRectMake(padX, y, colW, 18), 11.5, AK_FONT_REGULAR,
                            msg0(C("NSColor"), "secondaryLabelColor"));
        vmsg1_id(g_docView, "addSubview:", emp);
        vmsg0(emp, "release");
        y += 26.0;
    } else {
        static const char *const slNames[] = {
            "Brightness", "Contrast", "Volume", "Red Gain", "Green Gain", "Blue Gain", "Software Dim"
        };
        for (int i = 0; i < snap.menu_slider_count && i < MAX_MENU_SLIDER_RULES; i++) {
            const MenuSliderRule *mr = &snap.menu_sliders[i];
            UiSchedCard *sc = &g_uiMenuSliders[g_uiMenuSliderCount++];
            memset(sc, 0, sizeof(*sc));
            copy_str(sc->id, sizeof(sc->id), mr->id);

            id card = msg1_rect(msg0(C("NSBox"), "alloc"), "initWithFrame:", CGRectMake(padX, y, colW, 42));
            vmsg1_uint(card, "setBoxType:", AK_BoxCustom);
            vmsg1_uint(card, "setTitlePosition:", AK_NoTitle);
            vmsg1_dbl(card, "setCornerRadius:", 8.0);
            vmsg1_dbl(card, "setBorderWidth:", 1.0);
            vmsg1_id(card, "setBorderColor:", msg0(C("NSColor"), "separatorColor"));
            vmsg1_id(card, "setFillColor:", msg0(C("NSColor"), "controlBackgroundColor"));
            vmsg1_uint(card, "setAutoresizingMask:", AK_ViewWidthSizable);

            id mLbl = make_label("Monitor:", CGRectMake(12, 12, 54, 17), 11.5, AK_FONT_REGULAR,
                                 msg0(C("NSColor"), "secondaryLabelColor"));
            vmsg1_id(card, "addSubview:", mLbl); vmsg0(mLbl, "release");

            sc->targetPop = make_popup(CGRectMake(68, 8, 225, 25), TAG_MSL_TARGET_BASE + i, "onMenuSliderTargetChanged:");
            populate_target_popup_generic(sc->targetPop, sc->target_ids, &sc->target_count,
                                          known, knownCount, mr->target_monitor_id);
            vmsg1_id(card, "addSubview:", sc->targetPop); vmsg0(sc->targetPop, "release");

            id cLbl = make_label("Control:", CGRectMake(305, 12, 50, 17), 11.5, AK_FONT_REGULAR,
                                 msg0(C("NSColor"), "secondaryLabelColor"));
            vmsg1_id(card, "addSubview:", cLbl); vmsg0(cLbl, "release");

            id fPop = make_popup(CGRectMake(357, 8, 155, 25), TAG_MSL_FEAT_BASE + i, "onMenuSliderFeatureChanged:");
            for (int f = 0; f < 7; f++) vmsg1_id(fPop, "addItemWithTitle:", ns_str(slNames[f]));
            vmsg1_int(fPop, "selectItemAtIndex:", feature_to_slider_pop_idx(mr->feature));
            vmsg1_id(card, "addSubview:", fPop); vmsg0(fPop, "release");

            id delB = make_button("Delete", CGRectMake(colW - 78, 9, 66, 24), TAG_MSL_DEL_BASE + i, "onDeleteMenuSlider:");
            vmsg1_uint(delB, "setAutoresizingMask:", AK_ViewMinXMargin);
            vmsg1_id(card, "addSubview:", delB); vmsg0(delB, "release");

            vmsg1_id(g_docView, "addSubview:", card); vmsg0(card, "release");
            y += 48.0;
        }
    }

    y += 10.0;
    /* Section 2: Per-Display Gamma Filter */
    id hF = make_label("Per-Display Gamma Filters", CGRectMake(padX, y, colW, 20), 14.0, AK_FONT_SEMIBOLD,
                       msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", hF); vmsg0(hF, "release");
    y += 24.0;

    for (int i = 0; i < knownCount && i < MAX_KNOWN_MONITORS; i++) {
        const KnownMonitorView *m = &known[i];
        UiMonRow *row = &g_uiMonRows[g_uiMonCount++];
        memset(row, 0, sizeof(*row));
        copy_str(row->hardware_id, sizeof(row->hardware_id), m->hardware_id);
        row->is_connected = m->is_connected;

        id card = msg1_rect(msg0(C("NSBox"), "alloc"), "initWithFrame:", CGRectMake(padX, y, colW, 42));
        vmsg1_uint(card, "setBoxType:", AK_BoxCustom);
        vmsg1_uint(card, "setTitlePosition:", AK_NoTitle);
        vmsg1_dbl(card, "setCornerRadius:", 8.0);
        vmsg1_dbl(card, "setBorderWidth:", 1.0);
        vmsg1_id(card, "setBorderColor:", msg0(C("NSColor"), "separatorColor"));
        vmsg1_id(card, "setFillColor:", msg0(C("NSColor"), "controlBackgroundColor"));
        vmsg1_uint(card, "setAutoresizingMask:", AK_ViewWidthSizable);

        char tbuf[192];
        snprintf(tbuf, sizeof(tbuf), "%s%s", m->display_name, m->is_connected ? "" : " (Offline)");
        id nLbl = make_label(tbuf, CGRectMake(12, 12, colW - 230, 18), 12.5, AK_FONT_MEDIUM,
                             msg0(C("NSColor"), m->is_connected ? "labelColor" : "secondaryLabelColor"));
        vmsg1_id(card, "addSubview:", nLbl); vmsg0(nLbl, "release");

        id fPop = make_popup(CGRectMake(colW - 208, 8, 196, 25), TAG_SL_FILTER_BASE + i, "onMonitorFilterChanged:");
        add_gamma_popup_items(fPop, NULL, true, &snap);
        vmsg1_int(fPop, "selectItemAtIndex:", popup_idx_from_gamma_mode(m->gamma_filter, false, true, &snap));
        vmsg1_bool(fPop, "setEnabled:", m->is_connected ? YES : NO);
        vmsg1_uint(fPop, "setAutoresizingMask:", AK_ViewMinXMargin);
        vmsg1_id(card, "addSubview:", fPop); vmsg0(fPop, "release");

        vmsg1_id(g_docView, "addSubview:", card); vmsg0(card, "release");
        y += 48.0;
    }

    y += 10.0;
    /* Section 3: Custom Gamma Filters */
    id hC = make_label("Custom Gamma Filters", CGRectMake(padX, y, 260, 20), 14.0, AK_FONT_SEMIBOLD,
                       msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", hC); vmsg0(hC, "release");

    id addG = make_button("+ Add Gamma Filter", CGRectMake(padX + colW - 154, y - 3, 154, 26), 602, "onAddCustomGammaClicked:");
    vmsg1_uint(addG, "setAutoresizingMask:", AK_ViewMinXMargin);
    vmsg1_id(g_docView, "addSubview:", addG); vmsg0(addG, "release");
    y += 26.0;

    if (snap.custom_gamma_count == 0) {
        id emp = make_label("No custom gamma filters yet. Build custom R/G/B %, gamma exponent (50-300%), and invert curves.",
                            CGRectMake(padX, y, colW, 18), 11.5, AK_FONT_REGULAR,
                            msg0(C("NSColor"), "secondaryLabelColor"));
        vmsg1_id(g_docView, "addSubview:", emp); vmsg0(emp, "release");
        y += 24.0;
    } else {
        for (int i = 0; i < snap.custom_gamma_count && i < MAX_CUSTOM_GAMMA_FILTERS; i++) {
            const CustomGammaFilter *f = &snap.custom_gammas[i];
            copy_str(g_uiCustomGammaIds[g_uiCustomGammaCount++], 64, f->id);
            bool expanded = (g_expandedCustomGammaId[0] && strcmp(g_expandedCustomGammaId, f->id) == 0);
            double cardH = expanded ? 192.0 : 42.0;

            id card = msg1_rect(msg0(C("NSBox"), "alloc"), "initWithFrame:", CGRectMake(padX, y, colW, cardH));
            vmsg1_uint(card, "setBoxType:", AK_BoxCustom);
            vmsg1_uint(card, "setTitlePosition:", AK_NoTitle);
            vmsg1_dbl(card, "setCornerRadius:", 8.0);
            vmsg1_dbl(card, "setBorderWidth:", 1.0);
            vmsg1_id(card, "setBorderColor:", msg0(C("NSColor"), "separatorColor"));
            vmsg1_id(card, "setFillColor:", msg0(C("NSColor"), "controlBackgroundColor"));
            vmsg1_uint(card, "setAutoresizingMask:", AK_ViewWidthSizable);

            /* Header row: vector-colored NSBox + transparent centered NSTextField */
            id nb = msg1_rect(msg0(C("NSBox"), "alloc"), "initWithFrame:", CGRectMake(10, 8, 165, 26));
            vmsg1_uint(nb, "setBoxType:", AK_BoxCustom);
            vmsg1_uint(nb, "setTitlePosition:", AK_NoTitle);
            vmsg1_dbl(nb, "setCornerRadius:", 5.0);
            vmsg1_dbl(nb, "setBorderWidth:", 1.0);
            vmsg1_id(nb, "setBorderColor:", msg0(C("NSColor"), "separatorColor"));
            ((void (*)(id, SEL, CGSize))(void *)objc_msgSend)(nb, S("setContentViewMargins:"), CGSizeMake(0.0, 0.0));
            id nf = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", CGRectMake(8, 4, 149, 18));
            vmsg1_bool(nf, "setEditable:", YES); vmsg1_bool(nf, "setBezeled:", NO); vmsg1_bool(nf, "setDrawsBackground:", NO);
            vmsg1_uint(nf, "setFocusRingType:", AK_FocusRingNone);
            vmsg1_int(nf, "setAlignment:", AK_AlignCenter);
            vmsg1_id(nf, "setStringValue:", ns_str(f->name));
            id nFont = ((id (*)(id, SEL, double, double))(void *)objc_msgSend)(
                C("NSFont"), S("systemFontOfSize:weight:"), 12.0, AK_FONT_SEMIBOLD);
            vmsg1_id(nf, "setFont:", nFont);
            vmsg1_int(nf, "setTag:", TAG_CG_NAME_BASE + i);
            vmsg1_id(nf, "setDelegate:", g_uiTarget);
            g_uiCustomGammaNameBoxes[i] = nb;
            g_uiCustomGammaNameFields[i] = nf;
            apply_cg_name_vector_colors(i);
            vmsg1_id(nb, "addSubview:", nf); vmsg0(nf, "release");
            vmsg1_id(card, "addSubview:", nb); vmsg0(nb, "release");

            if (!expanded) {
                char sum[96];
                snprintf(sum, sizeof(sum), "R%d%%  G%d%%  B%d%%  γ%d%%%s",
                         f->red_pct, f->green_pct, f->blue_pct, f->gamma_x100,
                         f->invert ? "  (Invert)" : "");
                id sumL = make_label(sum, CGRectMake(186, 13, colW - 340, 16), 11.5, AK_FONT_REGULAR,
                                     msg0(C("NSColor"), "secondaryLabelColor"));
                vmsg1_id(card, "addSubview:", sumL); vmsg0(sumL, "release");
            } else {
                id inv = make_checkbox("Invert", CGRectMake(186, 11, 64, 20), TAG_CG_INV_BASE + i, f->invert, "onCustomGammaInvert:");
                vmsg1_id(card, "addSubview:", inv); vmsg0(inv, "release");
            }

            id edB = make_button(expanded ? "Done" : "Edit", CGRectMake(colW - 142, 9, 60, 24),
                                 TAG_CG_EDIT_BASE + i, "onCustomGammaEdit:");
            vmsg1_uint(edB, "setAutoresizingMask:", AK_ViewMinXMargin);
            vmsg1_id(card, "addSubview:", edB); vmsg0(edB, "release");

            id delB = make_button("Delete", CGRectMake(colW - 76, 9, 66, 24), TAG_CG_DEL_BASE + i, "onDeleteCustomGamma:");
            vmsg1_uint(delB, "setAutoresizingMask:", AK_ViewMinXMargin);
            vmsg1_id(card, "addSubview:", delB); vmsg0(delB, "release");

            if (expanded) {
                static const char *const chNames[4] = { "Red", "Green", "Blue", "Gamma" };
                const int chVals[4] = { f->red_pct, f->green_pct, f->blue_pct, f->gamma_x100 };
                const double chMin[4] = { 0.0, 0.0, 0.0, 50.0 };
                const double chMax[4] = { 100.0, 100.0, 100.0, 300.0 };
                const long chTags[4] = {
                    TAG_CG_SL_R_BASE + i, TAG_CG_SL_G_BASE + i,
                    TAG_CG_SL_B_BASE + i, TAG_CG_SL_GAMMA_BASE + i
                };
                for (int c = 0; c < 4; c++) {
                    double ry = 40.0 + (double)c * 26.0;
                    id cl = make_label(chNames[c], CGRectMake(12, ry + 2, 48, 16), 11.5, AK_FONT_MEDIUM,
                                       msg0(C("NSColor"), "labelColor"));
                    vmsg1_id(card, "addSubview:", cl); vmsg0(cl, "release");

                    id sl = msg1_rect(msg0(C("NSSlider"), "alloc"), "initWithFrame:", CGRectMake(64, ry, colW - 126, 20));
                    vmsg1_dbl(sl, "setMinValue:", chMin[c]);
                    vmsg1_dbl(sl, "setMaxValue:", chMax[c]);
                    vmsg1_int(sl, "setIntegerValue:", chVals[c]);
                    vmsg1_bool(sl, "setContinuous:", YES);
                    vmsg1_int(sl, "setTag:", chTags[c]);
                    vmsg1_id(sl, "setTarget:", g_uiTarget);
                    vmsg1_sel(sl, "setAction:", S("onCustomGammaSlider:"));
                    vmsg1_uint(sl, "setAutoresizingMask:", AK_ViewWidthSizable);
                    vmsg1_id(card, "addSubview:", sl); vmsg0(sl, "release");

                    char vb[16]; snprintf(vb, sizeof(vb), "%d%%", chVals[c]);
                    id vl = make_label(vb, CGRectMake(colW - 56, ry + 2, 44, 16), 11.5, AK_FONT_MEDIUM,
                                       msg0(C("NSColor"), "secondaryLabelColor"));
                    vmsg1_int(vl, "setAlignment:", AK_AlignRight);
                    vmsg1_uint(vl, "setAutoresizingMask:", AK_ViewMinXMargin);
                    g_uiCustomGammaValLabels[i][c] = vl;
                    vmsg1_id(card, "addSubview:", vl); vmsg0(vl, "release");
                }

                Class pvCls = objc_getClass("M1DdcGammaPreviewView");
                id pv = msg1_rect(msg0((id)pvCls, "alloc"), "initWithFrame:", CGRectMake(10, 150, colW - 20, 32));
                vmsg1_uint(pv, "setAutoresizingMask:", AK_ViewWidthSizable);
                g_uiCustomGammaPreviews[i] = pv;
                vmsg1_id(card, "addSubview:", pv); vmsg0(pv, "release");
            }

            vmsg1_id(g_docView, "addSubview:", card); vmsg0(card, "release");
            y += cardH + 6.0;
        }
    }

    y += 10.0;
    /* Section 4: Optional macOS System Color Filters */
    id h2 = make_label("Optional macOS System Color Filters", CGRectMake(padX, y, colW, 20), 14.0, AK_FONT_SEMIBOLD,
                       msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", h2); vmsg0(h2, "release");
    y += 24.0;

    bool avail = sysfilter_is_available();
    id sysChk = make_checkbox("Unlock macOS Grayscale stacking in menu bar Display Filters (uses UniversalAccess)",
                              CGRectMake(padX, y, colW, 22), TAG_SL_SYS_FILTER_CHK,
                              snap.enable_system_color_filters && avail, "onSysFilterOptInChanged:");
    if (!avail) {
        vmsg1_bool(sysChk, "setEnabled:", NO);
        vmsg1_id(sysChk, "setToolTip:", ns_str("UniversalAccess Grayscale API was not found on this macOS version."));
    }
    vmsg1_id(g_docView, "addSubview:", sysChk); vmsg0(sysChk, "release");
    y += 24.0;

    id sysSub = make_label("Software Dim scales the active gamma curve (including Darkroom & custom filters) down to 10%.",
                           CGRectMake(padX + 20, y, colW - 20, 18), 11.0, AK_FONT_REGULAR,
                           msg0(C("NSColor"), "secondaryLabelColor"));
    vmsg1_id(g_docView, "addSubview:", sysSub); vmsg0(sysSub, "release");
    y += 30.0;

    *outH = y;
}

static void format_opt_pct(int v, char *out, size_t cap) {
    if (v < 0) out[0] = '\0';
    else snprintf(out, cap, "%d", v);
}

static void populate_running_apps_for_trigger(UiTriggerRow *tr) {
    if (!tr || !tr->runningPop) return;
    vmsg0(tr->runningPop, "removeAllItems");
    tr->run_count = 0;
    vmsg1_id(tr->runningPop, "addItemWithTitle:", ns_str("Running..."));

    id ws = msg0(C("NSWorkspace"), "sharedWorkspace");
    id apps = ws ? msg0(ws, "runningApplications") : nil;
    unsigned long n = apps ? umsg0(apps, "count") : 0;
    for (unsigned long i = 0; i < n && tr->run_count < 64; i++) {
        id ra = ((id (*)(id, SEL, unsigned long))(void *)objc_msgSend)(apps, S("objectAtIndex:"), i);
        if (!ra || imsg0(ra, "activationPolicy") != 0) continue;
        const char *bid = ns_utf8(msg0(ra, "bundleIdentifier"));
        const char *name = ns_utf8(msg0(ra, "localizedName"));
        if (!bid || !*bid) continue;
        int idx = tr->run_count++;
        copy_str(tr->run_bundles[idx], 128, bid);
        copy_str(tr->run_names[idx], 128, (name && *name) ? name : bid);
        vmsg1_id(tr->runningPop, "addItemWithTitle:", ns_str(tr->run_names[idx]));
    }
    vmsg1_int(tr->runningPop, "selectItemAtIndex:", 0);
}

static void rebuild_presets_schedules_page(double pageW, double *outH) {
    double padX = 20.0;
    double y = 16.0;
    double colW = pageW - padX * 2.0;
    if (colW < 560.0) colW = 560.0;

    settings_lock();
    AppSettings snap = g_appSettings;
    settings_unlock();

    KnownMonitorView known[MAX_KNOWN_MONITORS];
    int knownCount = brightness_get_known_monitors(known, MAX_KNOWN_MONITORS);

    /* Section A: Presets */
    id h1 = make_label("Presets", CGRectMake(padX, y, 260, 22), 15.0, AK_FONT_SEMIBOLD,
                       msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", h1); vmsg0(h1, "release");

    id addP = make_button("+ Add Preset", CGRectMake(padX + colW - 122, y - 3, 122, 26), 401, "onAddPresetClicked:");
    vmsg1_uint(addP, "setAutoresizingMask:", AK_ViewMinXMargin);
    vmsg1_id(g_docView, "addSubview:", addP); vmsg0(addP, "release");
    y += 24.0;

    id s1 = make_label("Define reusable display configurations, then attach triggers below (app switch or time schedule).",
                       CGRectMake(padX, y, colW, 18), 11.5, AK_FONT_REGULAR,
                       msg0(C("NSColor"), "secondaryLabelColor"));
    vmsg1_id(g_docView, "addSubview:", s1); vmsg0(s1, "release");
    y += 24.0;

    if (snap.app_preset_count == 0) {
        id emp = make_label("No presets yet. Click '+ Add Preset' to create one.",
                            CGRectMake(padX, y, colW, 20), 12.0, AK_FONT_REGULAR,
                            msg0(C("NSColor"), "secondaryLabelColor"));
        vmsg1_id(g_docView, "addSubview:", emp); vmsg0(emp, "release");
        y += 28.0;
    } else {
        for (int i = 0; i < snap.app_preset_count && i < MAX_APP_PRESETS; i++) {
            const AppPresetRule *p = &snap.app_presets[i];
            UiPresetCard *pc = &g_uiPresets[g_uiPresetCount++];
            memset(pc, 0, sizeof(*pc));
            copy_str(pc->id, sizeof(pc->id), p->id);

            double cardH = 74.0;
            id card = msg1_rect(msg0(C("NSBox"), "alloc"), "initWithFrame:", CGRectMake(padX, y, colW, cardH));
            vmsg1_uint(card, "setBoxType:", AK_BoxCustom);
            vmsg1_uint(card, "setTitlePosition:", AK_NoTitle);
            vmsg1_dbl(card, "setCornerRadius:", 8.0);
            vmsg1_dbl(card, "setBorderWidth:", 1.0);
            vmsg1_id(card, "setBorderColor:", msg0(C("NSColor"), "separatorColor"));
            vmsg1_id(card, "setFillColor:", msg0(C("NSColor"), "controlBackgroundColor"));
            vmsg1_uint(card, "setAutoresizingMask:", AK_ViewWidthSizable);

            /* Row 1: Name, Monitor, Filter, Enable, Delete */
            id nF = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", CGRectMake(12, 9, 130, 22));
            vmsg1_bool(nF, "setEditable:", YES); vmsg1_bool(nF, "setBezeled:", YES); vmsg1_bool(nF, "setDrawsBackground:", YES);
            vmsg1_id(nF, "setPlaceholderString:", ns_str("Preset name"));
            const char *pname = p->app_name[0] ? p->app_name : (p->bundle_id[0] ? p->bundle_id : "");
            vmsg1_id(nF, "setStringValue:", ns_str(pname));
            vmsg1_int(nF, "setTag:", TAG_PR_NAME_BASE + i);
            vmsg1_id(nF, "setDelegate:", g_uiTarget);
            vmsg1_id(card, "addSubview:", nF); vmsg0(nF, "release");

            pc->targetPop = make_popup(CGRectMake(150, 7, 175, 25), TAG_PR_TARGET_BASE + i, "onPresetTarget:");
            populate_target_popup_generic(pc->targetPop, pc->target_ids, &pc->target_count,
                                          known, knownCount, p->target_monitor_id);
            vmsg1_id(card, "addSubview:", pc->targetPop); vmsg0(pc->targetPop, "release");

            id gPop = make_popup(CGRectMake(332, 7, 165, 25), TAG_PR_GAMMA_BASE + i, "onPresetGamma:");
            add_gamma_popup_items(gPop, "Filter: Unchanged", true, &snap);
            vmsg1_int(gPop, "selectItemAtIndex:", popup_idx_from_gamma_mode(p->gamma_filter, true, true, &snap));
            vmsg1_id(card, "addSubview:", gPop); vmsg0(gPop, "release");

            id enChk = make_checkbox("On", CGRectMake(colW - 122, 10, 42, 20), TAG_PR_ENABLE_BASE + i,
                                     p->enabled, "onPresetEnable:");
            vmsg1_uint(enChk, "setAutoresizingMask:", AK_ViewMinXMargin);
            vmsg1_id(card, "addSubview:", enChk); vmsg0(enChk, "release");

            id delB = make_button("Delete", CGRectMake(colW - 76, 8, 66, 24), TAG_PR_DEL_BASE + i, "onPresetDelete:");
            vmsg1_uint(delB, "setAutoresizingMask:", AK_ViewMinXMargin);
            vmsg1_id(card, "addSubview:", delB); vmsg0(delB, "release");

            /* Row 2: Bri %, Con %, Pause Night Shift */
            char bbuf[16], cbuf[16];
            format_opt_pct(p->brightness, bbuf, sizeof(bbuf));
            format_opt_pct(p->contrast, cbuf, sizeof(cbuf));

            id bL = make_label("Bri %:", CGRectMake(12, 43, 42, 17), 11.5, AK_FONT_REGULAR,
                               msg0(C("NSColor"), "secondaryLabelColor"));
            vmsg1_id(card, "addSubview:", bL); vmsg0(bL, "release");
            id bF = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", CGRectMake(56, 40, 56, 22));
            vmsg1_bool(bF, "setEditable:", YES); vmsg1_bool(bF, "setBezeled:", YES); vmsg1_bool(bF, "setDrawsBackground:", YES);
            vmsg1_id(bF, "setPlaceholderString:", ns_str("--"));
            vmsg1_id(bF, "setStringValue:", ns_str(bbuf));
            vmsg1_int(bF, "setAlignment:", AK_AlignRight);
            vmsg1_int(bF, "setTag:", TAG_PR_BRI_BASE + i);
            vmsg1_id(bF, "setDelegate:", g_uiTarget);
            vmsg1_id(card, "addSubview:", bF); vmsg0(bF, "release");

            id cL = make_label("Con %:", CGRectMake(126, 43, 46, 17), 11.5, AK_FONT_REGULAR,
                               msg0(C("NSColor"), "secondaryLabelColor"));
            vmsg1_id(card, "addSubview:", cL); vmsg0(cL, "release");
            id cF = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", CGRectMake(174, 40, 56, 22));
            vmsg1_bool(cF, "setEditable:", YES); vmsg1_bool(cF, "setBezeled:", YES); vmsg1_bool(cF, "setDrawsBackground:", YES);
            vmsg1_id(cF, "setPlaceholderString:", ns_str("--"));
            vmsg1_id(cF, "setStringValue:", ns_str(cbuf));
            vmsg1_int(cF, "setAlignment:", AK_AlignRight);
            vmsg1_int(cF, "setTag:", TAG_PR_CON_BASE + i);
            vmsg1_id(cF, "setDelegate:", g_uiTarget);
            vmsg1_id(card, "addSubview:", cF); vmsg0(cF, "release");

            id nsChk = make_checkbox("Pause Night Shift while active", CGRectMake(250, 41, 230, 20),
                                     TAG_PR_NS_BASE + i, p->disable_night_shift, "onPresetNightShift:");
            vmsg1_id(card, "addSubview:", nsChk); vmsg0(nsChk, "release");

            vmsg1_id(g_docView, "addSubview:", card); vmsg0(card, "release");
            y += cardH + 8.0;
        }
    }

    y += 14.0;
    /* Section B: Triggers Table */
    id h2 = make_label("Triggers", CGRectMake(padX, y, 260, 22), 15.0, AK_FONT_SEMIBOLD,
                       msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", h2); vmsg0(h2, "release");

    id addT = make_button("+ Add Trigger", CGRectMake(padX + colW - 122, y - 3, 122, 26), 403, "onAddTriggerClicked:");
    vmsg1_uint(addT, "setAutoresizingMask:", AK_ViewMinXMargin);
    vmsg1_id(g_docView, "addSubview:", addT); vmsg0(addT, "release");
    y += 24.0;

    if (snap.trigger_count == 0) {
        id emp = make_label("No triggers yet. Click '+ Add Trigger' to activate a preset by app switch or scheduled time.",
                            CGRectMake(padX, y, colW, 20), 12.0, AK_FONT_REGULAR,
                            msg0(C("NSColor"), "secondaryLabelColor"));
        vmsg1_id(g_docView, "addSubview:", emp); vmsg0(emp, "release");
        y += 28.0;
    } else {
        /* Table header */
        id th1 = make_label("PRESET", CGRectMake(padX + 10, y, 130, 14), 10.5, AK_FONT_SEMIBOLD, msg0(C("NSColor"), "secondaryLabelColor"));
        id th2 = make_label("WHEN", CGRectMake(padX + 148, y, 120, 14), 10.5, AK_FONT_SEMIBOLD, msg0(C("NSColor"), "secondaryLabelColor"));
        id th3 = make_label("CONDITION", CGRectMake(padX + 276, y, 220, 14), 10.5, AK_FONT_SEMIBOLD, msg0(C("NSColor"), "secondaryLabelColor"));
        vmsg1_id(g_docView, "addSubview:", th1); vmsg0(th1, "release");
        vmsg1_id(g_docView, "addSubview:", th2); vmsg0(th2, "release");
        vmsg1_id(g_docView, "addSubview:", th3); vmsg0(th3, "release");
        y += 18.0;

        for (int i = 0; i < snap.trigger_count && i < MAX_PRESET_TRIGGERS; i++) {
            const PresetTrigger *t = &snap.triggers[i];
            UiTriggerRow *tr = &g_uiTriggers[g_uiTriggerCount++];
            memset(tr, 0, sizeof(*tr));
            copy_str(tr->id, 64, t->id);

            id row = msg1_rect(msg0(C("NSBox"), "alloc"), "initWithFrame:", CGRectMake(padX, y, colW, 40));
            vmsg1_uint(row, "setBoxType:", AK_BoxCustom);
            vmsg1_uint(row, "setTitlePosition:", AK_NoTitle);
            vmsg1_dbl(row, "setCornerRadius:", 6.0);
            vmsg1_dbl(row, "setBorderWidth:", 1.0);
            vmsg1_id(row, "setBorderColor:", msg0(C("NSColor"), "separatorColor"));
            vmsg1_id(row, "setFillColor:", msg0(C("NSColor"), "controlBackgroundColor"));
            vmsg1_uint(row, "setAutoresizingMask:", AK_ViewWidthSizable);

            /* Col 1: Preset */
            id pPop = make_popup(CGRectMake(8, 7, 134, 25), TAG_TR_PRESET_BASE + i, "onTriggerPreset:");
            if (snap.app_preset_count == 0) {
                vmsg1_id(pPop, "addItemWithTitle:", ns_str("(No presets)"));
                vmsg1_bool(pPop, "setEnabled:", NO);
            } else {
                int sel = 0;
                for (int p = 0; p < snap.app_preset_count; p++) {
                    const AppPresetRule *pr = &snap.app_presets[p];
                    const char *nm = pr->app_name[0] ? pr->app_name : (pr->bundle_id[0] ? pr->bundle_id : "Preset");
                    vmsg1_id(pPop, "addItemWithTitle:", ns_str(nm));
                    if (t->preset_id[0] && strcmp(t->preset_id, pr->id) == 0) sel = p;
                }
                vmsg1_int(pPop, "selectItemAtIndex:", sel);
            }
            vmsg1_id(row, "addSubview:", pPop); vmsg0(pPop, "release");

            /* Col 2: Trigger Type */
            id tyPop = make_popup(CGRectMake(146, 7, 124, 25), TAG_TR_TYPE_BASE + i, "onTriggerType:");
            vmsg1_id(tyPop, "addItemWithTitle:", ns_str("App Activates"));
            vmsg1_id(tyPop, "addItemWithTitle:", ns_str("Time (HH:MM)"));
            vmsg1_int(tyPop, "selectItemAtIndex:", (t->type == 1) ? 1 : 0);
            vmsg1_id(row, "addSubview:", tyPop); vmsg0(tyPop, "release");

            /* Col 3: Condition */
            if (t->type == 1) {
                char tbuf[16];
                snprintf(tbuf, sizeof(tbuf), "%02d:%02d", t->hour, t->minute);
                id tmF = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", CGRectMake(276, 9, 64, 22));
                vmsg1_bool(tmF, "setEditable:", YES); vmsg1_bool(tmF, "setBezeled:", YES); vmsg1_bool(tmF, "setDrawsBackground:", YES);
                vmsg1_id(tmF, "setStringValue:", ns_str(tbuf));
                vmsg1_int(tmF, "setAlignment:", AK_AlignCenter);
                vmsg1_int(tmF, "setTag:", TAG_TR_TIME_BASE + i);
                vmsg1_id(tmF, "setDelegate:", g_uiTarget);
                vmsg1_id(row, "addSubview:", tmF); vmsg0(tmF, "release");

                id tHint = make_label("24h daily", CGRectMake(348, 12, 80, 16), 11.0, AK_FONT_REGULAR, msg0(C("NSColor"), "secondaryLabelColor"));
                vmsg1_id(row, "addSubview:", tHint); vmsg0(tHint, "release");
            } else {
                const char *appTxt = t->app_name[0] ? t->app_name : (t->bundle_id[0] ? t->bundle_id : "None");
                id aL = make_label(appTxt, CGRectMake(276, 12, 108, 16), 11.5, AK_FONT_MEDIUM,
                                   msg0(C("NSColor"), t->bundle_id[0] ? "labelColor" : "secondaryLabelColor"));
                vmsg1_id(row, "addSubview:", aL); vmsg0(aL, "release");

                id brw = make_button("...", CGRectMake(388, 8, 34, 24), TAG_TR_BROWSE_BASE + i, "onTriggerBrowse:");
                vmsg1_id(brw, "setToolTip:", ns_str("Browse Applications..."));
                vmsg1_id(row, "addSubview:", brw); vmsg0(brw, "release");

                tr->runningPop = make_popup(CGRectMake(426, 7, 110, 25), TAG_TR_RUNNING_BASE + i, "onTriggerRunning:");
                populate_running_apps_for_trigger(tr);
                vmsg1_id(row, "addSubview:", tr->runningPop); vmsg0(tr->runningPop, "release");
            }

            /* Col 4: On + Delete */
            id enChk = make_checkbox("", CGRectMake(colW - 102, 10, 24, 20), TAG_TR_ENABLE_BASE + i,
                                     t->enabled, "onTriggerEnable:");
            vmsg1_uint(enChk, "setAutoresizingMask:", AK_ViewMinXMargin);
            vmsg1_id(row, "addSubview:", enChk); vmsg0(enChk, "release");

            id delB = make_button("Delete", CGRectMake(colW - 76, 8, 66, 24), TAG_TR_DEL_BASE + i, "onTriggerDelete:");
            vmsg1_uint(delB, "setAutoresizingMask:", AK_ViewMinXMargin);
            vmsg1_id(row, "addSubview:", delB); vmsg0(delB, "release");

            vmsg1_id(g_docView, "addSubview:", row); vmsg0(row, "release");
            y += 45.0;
        }
    }

    *outH = y + 16.0;
}

static void add_click_action_row(double padX, double y, const char *label,
                                 long actTag, int actVal,
                                 long gammaTag, int gammaVal,
                                 long presetTag, const char *presetId,
                                 const AppSettings *snap) {
    static const char *const actItems[] = {
        "Open Popout Menu",
        "None (Do nothing)",
        "Toggle Systemwide Gamma Curve",
        "Toggle Grayscale (macOS)",
        "Toggle Preset"
    };
    id lbl = make_label(label, CGRectMake(padX, y + 3, 140, 18), 12.5, AK_FONT_REGULAR,
                        msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", lbl);
    vmsg0(lbl, "release");

    id actPop = make_popup(CGRectMake(padX + 148, y, 238, 25), actTag, "onClickActionChanged:");
    for (int i = 0; i < 5; i++) vmsg1_id(actPop, "addItemWithTitle:", ns_str(actItems[i]));
    vmsg1_int(actPop, "selectItemAtIndex:", (actVal >= 0 && actVal <= 4) ? actVal : 0);
    vmsg1_id(g_docView, "addSubview:", actPop);
    vmsg0(actPop, "release");

    if (actVal == 2) {
        id gPop = make_popup(CGRectMake(padX + 396, y, 200, 25), gammaTag, "onClickGammaChanged:");
        add_gamma_popup_items(gPop, "Last Used", false, snap);
        vmsg1_int(gPop, "selectItemAtIndex:", popup_idx_from_gamma_mode(gammaVal, true, false, snap));
        vmsg1_id(g_docView, "addSubview:", gPop);
        vmsg0(gPop, "release");
    } else if (actVal == 4) {
        id pPop = make_popup(CGRectMake(padX + 396, y, 200, 25), presetTag, "onClickPresetChanged:");
        if (!snap || snap->app_preset_count == 0) {
            vmsg1_id(pPop, "addItemWithTitle:", ns_str("(None)"));
            vmsg1_int(pPop, "selectItemAtIndex:", 0);
            vmsg1_bool(pPop, "setEnabled:", NO);
        } else {
            g_uiClickPresetCount = 0;
            int selIdx = 0;
            for (int p = 0; p < snap->app_preset_count && g_uiClickPresetCount < MAX_APP_PRESETS; p++) {
                const AppPresetRule *pr = &snap->app_presets[p];
                copy_str(g_uiClickPresetIds[g_uiClickPresetCount], 64, pr->id);
                const char *title = pr->app_name[0] ? pr->app_name : (pr->bundle_id[0] ? pr->bundle_id : "Preset");
                vmsg1_id(pPop, "addItemWithTitle:", ns_str(title));
                if (presetId && *presetId && strcmp(pr->id, presetId) == 0) selIdx = g_uiClickPresetCount;
                g_uiClickPresetCount++;
            }
            vmsg1_int(pPop, "selectItemAtIndex:", selIdx);
        }
        vmsg1_id(g_docView, "addSubview:", pPop);
        vmsg0(pPop, "release");
    }
}

static void rebuild_general_page(double pageW, double *outH) {
    double padX = 20.0;
    double y = 18.0;
    double colW = pageW - padX * 2.0;

    settings_lock();
    AppSettings snap = g_appSettings;
    settings_unlock();

    id h1 = make_label("General & DDC Tuning", CGRectMake(padX, y, colW, 22), 15.0, AK_FONT_SEMIBOLD,
                       msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", h1);
    vmsg0(h1, "release");
    y += 28.0;

    bool login = snap.start_on_login || startup_is_enabled();
    g_genLoginChk = make_checkbox("Launch m1ddc Wrapper quietly at login (menu bar only)",
                                  CGRectMake(padX, y, colW, 22), 201, login, "onLoginChkChanged:");
    vmsg1_id(g_docView, "addSubview:", g_genLoginChk);
    vmsg0(g_genLoginChk, "release");
    y += 30.0;

    id wLbl = make_label("DDC Read Wait (ms):", CGRectMake(padX, y + 3, 170, 18), 12.5, AK_FONT_REGULAR,
                         msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", wLbl);
    vmsg0(wLbl, "release");

    char wbuf[16];
    snprintf(wbuf, sizeof(wbuf), "%d", snap.ddc_read_wait_ms);
    g_genWaitField = msg1_rect(msg0(C("NSTextField"), "alloc"), "initWithFrame:", CGRectMake(padX + 175, y + 1, 68, 23));
    vmsg1_bool(g_genWaitField, "setEditable:", YES);
    vmsg1_bool(g_genWaitField, "setBezeled:", YES);
    vmsg1_bool(g_genWaitField, "setDrawsBackground:", YES);
    vmsg1_id(g_genWaitField, "setStringValue:", ns_str(wbuf));
    vmsg1_int(g_genWaitField, "setAlignment:", AK_AlignRight);
    vmsg1_int(g_genWaitField, "setTag:", 203);
    vmsg1_id(g_genWaitField, "setDelegate:", g_uiTarget);
    vmsg1_id(g_docView, "addSubview:", g_genWaitField);
    vmsg0(g_genWaitField, "release");

    g_genWaitStepper = msg1_rect(msg0(C("NSStepper"), "alloc"), "initWithFrame:", CGRectMake(padX + 247, y + 1, 19, 23));
    vmsg1_dbl(g_genWaitStepper, "setMinValue:", 1.0);
    vmsg1_dbl(g_genWaitStepper, "setMaxValue:", (double)DDC_READ_WAIT_MAX_MS);
    vmsg1_dbl(g_genWaitStepper, "setIncrement:", 10.0);
    vmsg1_bool(g_genWaitStepper, "setValueWraps:", NO);
    vmsg1_int(g_genWaitStepper, "setIntegerValue:", snap.ddc_read_wait_ms);
    vmsg1_int(g_genWaitStepper, "setTag:", 204);
    vmsg1_id(g_genWaitStepper, "setTarget:", g_uiTarget);
    vmsg1_sel(g_genWaitStepper, "setAction:", S("onDdcWaitStepper:"));
    vmsg1_id(g_docView, "addSubview:", g_genWaitStepper);
    vmsg0(g_genWaitStepper, "release");

    id wHint = make_label("Default 50 ms. Increase if DDC reads fail on a monitor.",
                          CGRectMake(padX + 276, y + 4, colW - 276, 18), 11.5, AK_FONT_REGULAR,
                          msg0(C("NSColor"), "secondaryLabelColor"));
    vmsg1_id(g_docView, "addSubview:", wHint);
    vmsg0(wHint, "release");
    y += 46.0;

    id h2 = make_label("Menu Bar Click Actions", CGRectMake(padX, y, colW, 22), 15.0, AK_FONT_SEMIBOLD,
                       msg0(C("NSColor"), "labelColor"));
    vmsg1_id(g_docView, "addSubview:", h2);
    vmsg0(h2, "release");
    y += 28.0;

    add_click_action_row(padX, y, "Left-Click Action:",
                         501, snap.left_click_action, 503, snap.left_click_gamma,
                         TAG_CLICK_PRESET_LEFT, snap.left_click_preset_id, &snap);
    y += 32.0;
    add_click_action_row(padX, y, "Right-Click Action:",
                         502, snap.right_click_action, 504, snap.right_click_gamma,
                         TAG_CLICK_PRESET_RIGHT, snap.right_click_preset_id, &snap);
    y += 32.0;

    id hint = make_label("Open m1ddc Wrapper from Applications/Spotlight anytime to reopen Settings if both clicks are customized.",
                         CGRectMake(padX, y, colW, 18), 11.5, AK_FONT_REGULAR,
                         msg0(C("NSColor"), "secondaryLabelColor"));
    vmsg1_id(g_docView, "addSubview:", hint);
    vmsg0(hint, "release");
    y += 30.0;

    *outH = y;
}

static void rebuild_settings_page(bool reset_scroll) {
    if (!g_settingsWnd || !g_scrollView || !g_docView) return;
    g_suppressUiEvents = true;

    id clip = msg0(g_scrollView, "contentView");
    CGRect prevVis = rmsg0(clip, "bounds");
    CGRect svBounds = rmsg0(g_scrollView, "bounds");
    double pageW = svBounds.size.width > 100.0 ? svBounds.size.width : 700.0;

    clear_doc_view_children();

    double docH = 400.0;
    if (g_activeTab == 0) rebuild_general_page(pageW, &docH);
    else if (g_activeTab == 1) rebuild_displays_hotkeys_page(pageW, &docH);
    else if (g_activeTab == 2) rebuild_sliders_filters_page(pageW, &docH);
    else if (g_activeTab == 3) rebuild_presets_schedules_page(pageW, &docH);
    else rebuild_export_page(pageW, &docH);

    if (docH < svBounds.size.height) docH = svBounds.size.height;
    vmsg1_rect(g_docView, "setFrame:", CGRectMake(0, 0, pageW, docH));

    double targetY = reset_scroll ? 0.0 : prevVis.origin.y;
    if (targetY > docH - svBounds.size.height) targetY = docH - svBounds.size.height;
    if (targetY < 0.0) targetY = 0.0;
    ((void (*)(id, SEL, CGPoint))(void *)objc_msgSend)(clip, S("scrollToPoint:"), CGPointMake(0.0, targetY));
    vmsg1_id(g_scrollView, "reflectScrolledClipView:", clip);

    g_suppressUiEvents = false;
}

static id make_menu_item(const char *title, const char *action_sel, const char *key_eq) {
    return ((id (*)(id, SEL, id, SEL, id))(void *)objc_msgSend)(
        msg0(C("NSMenuItem"), "alloc"), S("initWithTitle:action:keyEquivalent:"),
        ns_str(title), action_sel ? S(action_sel) : NULL, ns_str(key_eq));
}

/* Menu Bar (NSStatusItem + NSMenuDelegate) */
static void rebuild_status_menu(id menu) {
    vmsg0(menu, "removeAllItems");
    g_menuSliderCount = 0;

    if (brightness_sync_native_monitors_now(false) > 0) {
        update_tray_pill_icon(false);
    }

    KnownMonitorView known[MAX_KNOWN_MONITORS];
    int n = brightness_get_known_monitors(known, MAX_KNOWN_MONITORS);
    settings_lock();
    bool showDefaultBri = g_appSettings.show_default_brightness_sliders;
    AppSettings snap = g_appSettings;
    settings_unlock();

    id hdr = make_menu_item("Displays", NULL, "");
    vmsg1_bool(hdr, "setEnabled:", NO);
    vmsg1_id(menu, "addItem:", hdr);
    vmsg0(hdr, "release");

    typedef struct { int monIdx; int feat; bool show_mon_name; } MenuRowSpec;
    MenuRowSpec rows[MAX_MENU_SLIDERS];
    int rowCount = 0;

    if (showDefaultBri) {
        for (int i = 0; i < n && rowCount < MAX_MENU_SLIDERS; i++) {
            if (!known[i].is_connected) continue;
            rows[rowCount].monIdx = i;
            rows[rowCount].feat = DDC_FEATURE_BRIGHTNESS;
            rows[rowCount].show_mon_name = true;
            rowCount++;
        }
    }
    for (int r = 0; r < snap.menu_slider_count && rowCount < MAX_MENU_SLIDERS; r++) {
        const MenuSliderRule *mr = &snap.menu_sliders[r];
        for (int i = 0; i < n && rowCount < MAX_MENU_SLIDERS; i++) {
            if (!known[i].is_connected) continue;
            bool match = (strcasecmp(mr->target_monitor_id, "ALL") == 0 ||
                          strcasecmp(known[i].hardware_id, mr->target_monitor_id) == 0 ||
                          (known[i].legacy_id[0] && strcasecmp(known[i].legacy_id, mr->target_monitor_id) == 0));
            if (!match) continue;
            bool nativeOnly = (known[i].is_internal || known[i].uses_display_services);
            bool ddcOnly = (mr->feature != DDC_FEATURE_BRIGHTNESS && mr->feature != DDC_FEATURE_GAMMA_DIM);
            if (nativeOnly && ddcOnly) continue;
            rows[rowCount].monIdx = i;
            rows[rowCount].feat = mr->feature;
            rows[rowCount].show_mon_name = false;
            rowCount++;
        }
    }

    int shown = 0;
    for (int rc = 0; rc < rowCount && g_menuSliderCount < MAX_MENU_SLIDERS; rc++) {
        int i = rows[rc].monIdx;
        int feat = rows[rc].feat;
        shown++;
        bool nativeOnly = (known[i].is_internal || known[i].uses_display_services);
        bool ddcOnly = (feat != DDC_FEATURE_BRIGHTNESS && feat != DDC_FEATURE_GAMMA_DIM);
        uint32_t bit = slider_bit_for_feature(feat);

        int val = known[i].current_brightness;
        if (feat == DDC_FEATURE_CONTRAST) val = known[i].current_contrast;
        else if (feat == DDC_FEATURE_VOLUME) val = known[i].current_volume;
        else if (feat == DDC_FEATURE_RED) val = known[i].current_red;
        else if (feat == DDC_FEATURE_GREEN) val = known[i].current_green;
        else if (feat == DDC_FEATURE_BLUE) val = known[i].current_blue;
        else if (feat == DDC_FEATURE_GAMMA_DIM) val = known[i].gamma_dim_pct > 0 ? known[i].gamma_dim_pct : 100;

        int idx = g_menuSliderCount++;
        copy_str(g_menuSliderIds[idx], sizeof(g_menuSliderIds[idx]), known[i].hardware_id);
        g_menuSliderFeatures[idx] = feat;

        bool unavail = false;
        const char *errMsg = NULL;
        if (feat != DDC_FEATURE_GAMMA_DIM && known[i].ddc_unavailable && !nativeOnly) {
            unavail = true;
            errMsg = known[i].ddc_error[0] ? known[i].ddc_error : "DDC/CI is not available for this display.";
        } else if (ddcOnly && (known[i].extra_unavail_mask & bit)) {
            unavail = true;
            errMsg = "This DDC/CI control is unsupported or did not respond on this display.";
        }

        char titleBuf[192];
        if (rows[rc].show_mon_name) {
            if (known[i].is_inactive_input) snprintf(titleBuf, sizeof(titleBuf), "%s (Other Input)", known[i].display_name);
            else copy_str(titleBuf, sizeof(titleBuf), known[i].display_name);
        } else {
            snprintf(titleBuf, sizeof(titleBuf), "%s — %s", known[i].display_name, feature_short_name(feat));
        }

        id rowView = msg1_rect(msg0(C("NSView"), "alloc"), "initWithFrame:", CGRectMake(0, 0, 270, 48));
        id nameL = make_label(titleBuf, CGRectMake(14, 26, 190, 16),
                              rows[rc].show_mon_name ? 12.0 : 11.5,
                              rows[rc].show_mon_name ? AK_FONT_SEMIBOLD : AK_FONT_MEDIUM,
                              msg0(C("NSColor"), unavail ? "secondaryLabelColor" : "labelColor"));
        vmsg1_id(rowView, "addSubview:", nameL);
        vmsg0(nameL, "release");

        char vbuf[24];
        if (unavail) copy_str(vbuf, sizeof(vbuf), "N/A");
        else snprintf(vbuf, sizeof(vbuf), "%d", val);

        id valL = make_label(vbuf, CGRectMake(208, 26, 48, 16), 11.5, AK_FONT_MEDIUM,
                             msg0(C("NSColor"), unavail ? "tertiaryLabelColor" : "secondaryLabelColor"));
        vmsg1_int(valL, "setAlignment:", AK_AlignRight);
        g_menuSliderLabels[idx] = valL;
        vmsg1_id(rowView, "addSubview:", valL);
        vmsg0(valL, "release");

        id sl = msg1_rect(msg0(C("NSSlider"), "alloc"), "initWithFrame:", CGRectMake(14, 4, 242, 20));
        vmsg1_dbl(sl, "setMinValue:", (feat == DDC_FEATURE_GAMMA_DIM) ? 10.0 : 0.0);
        vmsg1_dbl(sl, "setMaxValue:", 100.0);
        vmsg1_int(sl, "setIntegerValue:", val);
        vmsg1_bool(sl, "setContinuous:", YES);
        vmsg1_int(sl, "setTag:", TAG_MENU_SLIDER_BASE + idx);
        vmsg1_id(sl, "setTarget:", g_uiTarget);
        vmsg1_sel(sl, "setAction:", S("onMenuSliderChanged:"));
        if (unavail && errMsg) {
            vmsg1_bool(sl, "setEnabled:", NO);
            vmsg1_id(sl, "setToolTip:", ns_str(errMsg));
            vmsg1_id(rowView, "setToolTip:", ns_str(errMsg));
        }
        vmsg1_id(rowView, "addSubview:", sl);
        vmsg0(sl, "release");

        id item = make_menu_item("", NULL, "");
        vmsg1_id(item, "setView:", rowView);
        vmsg0(rowView, "release");
        vmsg1_id(menu, "addItem:", item);
        vmsg0(item, "release");
    }

    if (shown == 0) {
        id none = make_menu_item("No sliders configured", NULL, "");
        vmsg1_bool(none, "setEnabled:", NO);
        vmsg1_id(menu, "addItem:", none);
        vmsg0(none, "release");
    }

    vmsg1_id(menu, "addItem:", msg0(C("NSMenuItem"), "separatorItem"));

    /* Display Filters submenu (built-in + custom + optional macOS Grayscale) */
    id fltRoot = make_menu_item("Display Filters", NULL, "");
    id fltSub = msg0(msg0(C("NSMenu"), "alloc"), "init");
    int commonMode = -2;
    for (int i = 0; i < n; i++) {
        if (!known[i].is_connected) continue;
        if (commonMode == -2) commonMode = known[i].gamma_filter;
        else if (commonMode != known[i].gamma_filter) commonMode = -1;
    }
    for (int fm = 0; fm < GAMMA_FILTER_COUNT; fm++) {
        id fi = make_menu_item(gamma_filter_name(fm), "onMenuFilterSelected:", "");
        vmsg1_int(fi, "setTag:", fm);
        vmsg1_id(fi, "setTarget:", g_uiTarget);
        if (commonMode == fm) vmsg1_int(fi, "setState:", AK_StateOn);
        vmsg1_id(fltSub, "addItem:", fi);
        vmsg0(fi, "release");
    }
    for (int c = 0; c < snap.custom_gamma_count; c++) {
        int mode = GAMMA_FILTER_CUSTOM_BASE + c;
        const char *nm = snap.custom_gammas[c].name[0] ? snap.custom_gammas[c].name : "Custom Filter";
        id fi = make_menu_item(nm, "onMenuFilterSelected:", "");
        vmsg1_int(fi, "setTag:", mode);
        vmsg1_id(fi, "setTarget:", g_uiTarget);
        if (commonMode == mode) vmsg1_int(fi, "setState:", AK_StateOn);
        vmsg1_id(fltSub, "addItem:", fi);
        vmsg0(fi, "release");
    }
    settings_lock();
    bool allowSysFlt = g_appSettings.enable_system_color_filters;
    settings_unlock();
    if (allowSysFlt && sysfilter_is_available()) {
        vmsg1_id(fltSub, "addItem:", msg0(C("NSMenuItem"), "separatorItem"));
        id gi = make_menu_item("Grayscale (macOS)", "onMenuGrayscaleToggle:", "");
        vmsg1_id(gi, "setTarget:", g_uiTarget);
        if (sysfilter_is_grayscale()) vmsg1_int(gi, "setState:", AK_StateOn);
        vmsg1_id(fltSub, "addItem:", gi);
        vmsg0(gi, "release");
    }
    vmsg1_id(fltRoot, "setSubmenu:", fltSub);
    vmsg0(fltSub, "release");
    vmsg1_id(menu, "addItem:", fltRoot);
    vmsg0(fltRoot, "release");

    vmsg1_id(menu, "addItem:", msg0(C("NSMenuItem"), "separatorItem"));

    id refIt = make_menu_item("Refresh Displays", "onRefreshClicked:", "r");
    vmsg1_id(refIt, "setTarget:", g_uiTarget);
    vmsg1_id(menu, "addItem:", refIt);
    vmsg0(refIt, "release");

    id setIt = make_menu_item("Settings & Shortcuts...", "onOpenSettingsClicked:", ",");
    vmsg1_id(setIt, "setTarget:", g_uiTarget);
    vmsg1_id(menu, "addItem:", setIt);
    vmsg0(setIt, "release");

    vmsg1_id(menu, "addItem:", msg0(C("NSMenuItem"), "separatorItem"));

    id qIt = make_menu_item("Quit m1ddc Wrapper", "terminate:", "q");
    vmsg1_id(menu, "addItem:", qIt);
    vmsg0(qIt, "release");
}

/* Action & Delegate IMPs on M1DdcDelegate */
static void imp_menu_needs_update(id self, SEL _cmd, id menu) {
    (void)self; (void)_cmd;
    rebuild_status_menu(menu);
}

static void imp_menu_did_close(id self, SEL _cmd, id menu) {
    (void)self; (void)_cmd; (void)menu;
    g_menuSliderCount = 0;
    memset(g_menuSliderLabels, 0, sizeof(g_menuSliderLabels));
}

static void imp_on_menu_slider(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    long tag = imsg0(sender, "tag");
    int idx = (int)(tag - TAG_MENU_SLIDER_BASE);
    if (idx < 0 || idx >= g_menuSliderCount) return;
    int val = (int)imsg0(sender, "integerValue");
    int feat = g_menuSliderFeatures[idx];
    if (feat == DDC_FEATURE_BRIGHTNESS) {
        brightness_set_by_hardware_id(g_menuSliderIds[idx], val);
    } else if (brightness_set_extra_slider(g_menuSliderIds[idx], feat, val) && g_menuSliderLabels[idx]) {
        char buf[24];
        snprintf(buf, sizeof(buf), "%d", val);
        vmsg1_id(g_menuSliderLabels[idx], "setStringValue:", ns_str(buf));
    }
}

static void imp_on_menu_filter_selected(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int mode = (int)imsg0(sender, "tag");
    brightness_set_monitor_gamma("ALL", mode, -1);
    if (g_settingsWnd && g_activeTab == 2) rebuild_settings_page(false);
}

static void imp_on_click_action_changed(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    long tag = imsg0(sender, "tag");
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    if (sel < 0 || sel > 4) sel = 0;
    settings_lock();
    if (tag == 501) g_appSettings.left_click_action = sel;
    else if (tag == 502) g_appSettings.right_click_action = sel;
    settings_unlock();
    settings_save_locked(&g_appSettings);
    if (g_settingsWnd && g_activeTab == 0) rebuild_settings_page(false);
}

static void imp_on_click_gamma_changed(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    long tag = imsg0(sender, "tag");
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    settings_lock();
    int mode = gamma_mode_from_popup_idx(sel, true, false, &g_appSettings);
    if (tag == 503) g_appSettings.left_click_gamma = mode;
    else if (tag == 504) g_appSettings.right_click_gamma = mode;
    settings_unlock();
    settings_save_locked(&g_appSettings);
}

static void imp_on_click_preset_changed(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    long tag = imsg0(sender, "tag");
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    if (sel < 0 || sel >= g_uiClickPresetCount) return;
    settings_lock();
    if (tag == TAG_CLICK_PRESET_LEFT) copy_str(g_appSettings.left_click_preset_id, 64, g_uiClickPresetIds[sel]);
    else if (tag == TAG_CLICK_PRESET_RIGHT) copy_str(g_appSettings.right_click_preset_id, 64, g_uiClickPresetIds[sel]);
    settings_unlock();
    settings_save_locked(&g_appSettings);
}

static void perform_click_action(int act, int gamma_sel, const char *preset_id) {
    if (act == 0) {
        if (g_statusItem && g_statusMenu) vmsg1_id(g_statusItem, "popUpStatusItemMenu:", g_statusMenu);
        return;
    }
    if (act == 1) return;
    if (act == 3) {
        sysfilter_set_grayscale(!sysfilter_is_grayscale());
        return;
    }
    if (act == 4) {
        if (!preset_id || !*preset_id) return;
        AppPresetRule pr;
        bool found = false;
        settings_lock();
        for (int i = 0; i < g_appSettings.app_preset_count; i++) {
            if (strcmp(g_appSettings.app_presets[i].id, preset_id) == 0) {
                pr = g_appSettings.app_presets[i];
                found = true;
                break;
            }
        }
        settings_unlock();
        if (found) {
            brightness_apply_rule_values(pr.target_monitor_id, pr.brightness, pr.contrast,
                                         pr.volume, pr.red, pr.green, pr.blue, pr.gamma_filter);
            nightshift_set_override(pr.disable_night_shift);
        }
        return;
    }
    int last_gf = GAMMA_FILTER_DARKROOM;
    settings_lock();
    last_gf = g_appSettings.last_gamma_filter;
    int target_mode = (gamma_sel == 0) ? last_gf : gamma_sel;
    if (target_mode == GAMMA_FILTER_NONE || !gamma_mode_is_valid(target_mode, &g_appSettings)) {
        target_mode = GAMMA_FILTER_DARKROOM;
    }
    settings_unlock();
    bool any_active = false;
    pthread_mutex_lock(&g_cs);
    for (int i = 0; i < g_monitorCount; i++) {
        if (g_monitors[i].gamma_filter == target_mode) { any_active = true; break; }
    }
    pthread_mutex_unlock(&g_cs);
    brightness_set_monitor_gamma("ALL", any_active ? GAMMA_FILTER_NONE : target_mode, -1);
    if (g_settingsWnd && g_activeTab == 2) rebuild_settings_page(false);
}

static void imp_on_status_item_clicked(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    id app = msg0(C("NSApplication"), "sharedApplication");
    id ev = app ? msg0(app, "currentEvent") : nil;
    unsigned long etype = ev ? umsg0(ev, "type") : 0;
    unsigned long mods = ev ? umsg0(ev, "modifierFlags") : 0;
    int act = 0, gsel = 0;
    char pid[64] = "";
    settings_lock();
    if (etype == 4 || etype == 3 || (mods & AK_ModControl)) {
        act = g_appSettings.right_click_action;
        gsel = g_appSettings.right_click_gamma;
        copy_str(pid, sizeof(pid), g_appSettings.right_click_preset_id);
    } else {
        act = g_appSettings.left_click_action;
        gsel = g_appSettings.left_click_gamma;
        copy_str(pid, sizeof(pid), g_appSettings.left_click_preset_id);
    }
    settings_unlock();
    perform_click_action(act, gsel, pid);
}

static void imp_on_menu_grayscale_toggle(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    sysfilter_set_grayscale(!sysfilter_is_grayscale());
}

static void imp_on_default_bri_sliders(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    bool on = (imsg0(sender, "state") == AK_StateOn);
    settings_lock();
    g_appSettings.show_default_brightness_sliders = on;
    settings_unlock();
    settings_save_locked(&g_appSettings);
}

static int find_msl_idx_locked(const char *id) {
    for (int i = 0; i < g_appSettings.menu_slider_count; i++) {
        if (strcmp(g_appSettings.menu_sliders[i].id, id) == 0) return i;
    }
    return -1;
}

static void imp_on_add_menu_slider(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    settings_lock();
    if (g_appSettings.menu_slider_count < MAX_MENU_SLIDER_RULES) {
        MenuSliderRule *mr = &g_appSettings.menu_sliders[g_appSettings.menu_slider_count++];
        memset(mr, 0, sizeof(*mr));
        generate_rule_id(mr->id, sizeof(mr->id));
        copy_str(mr->target_monitor_id, sizeof(mr->target_monitor_id), "ALL");
        mr->feature = DDC_FEATURE_CONTRAST;
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    brightness_request_refresh();
    rebuild_settings_page(false);
}

static void imp_on_msl_target(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_MSL_TARGET_BASE);
    long sel = imsg0(sender, "indexOfSelectedItem");
    if (idx >= 0 && idx < g_uiMenuSliderCount && g_uiMenuSliders && sel >= 0 && sel < g_uiMenuSliders[idx].target_count) {
        settings_lock();
        int mIdx = find_msl_idx_locked(g_uiMenuSliders[idx].id);
        if (mIdx >= 0) {
            copy_str(g_appSettings.menu_sliders[mIdx].target_monitor_id, 128,
                     g_uiMenuSliders[idx].target_ids[sel]);
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
        brightness_request_refresh();
    }
}

static void imp_on_msl_feature(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_MSL_FEAT_BASE);
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    if (idx >= 0 && idx < g_uiMenuSliderCount && g_uiMenuSliders) {
        settings_lock();
        int mIdx = find_msl_idx_locked(g_uiMenuSliders[idx].id);
        if (mIdx >= 0) g_appSettings.menu_sliders[mIdx].feature = slider_pop_idx_to_feature(sel);
        settings_unlock();
        settings_save_locked(&g_appSettings);
        brightness_request_refresh();
    }
}

static void imp_on_msl_delete(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_MSL_DEL_BASE);
    if (idx >= 0 && idx < g_uiMenuSliderCount && g_uiMenuSliders) {
        settings_lock();
        int mIdx = find_msl_idx_locked(g_uiMenuSliders[idx].id);
        if (mIdx >= 0) {
            memmove(&g_appSettings.menu_sliders[mIdx], &g_appSettings.menu_sliders[mIdx + 1],
                    sizeof(MenuSliderRule) * (size_t)(g_appSettings.menu_slider_count - mIdx - 1));
            g_appSettings.menu_slider_count--;
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
        rebuild_settings_page(false);
    }
}

static int find_cg_idx_locked(const char *id) {
    for (int i = 0; i < g_appSettings.custom_gamma_count; i++) {
        if (strcmp(g_appSettings.custom_gammas[i].id, id) == 0) return i;
    }
    return -1;
}

static void imp_on_add_custom_gamma(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    settings_lock();
    if (g_appSettings.custom_gamma_count < MAX_CUSTOM_GAMMA_FILTERS) {
        CustomGammaFilter *f = &g_appSettings.custom_gammas[g_appSettings.custom_gamma_count++];
        memset(f, 0, sizeof(*f));
        generate_rule_id(f->id, sizeof(f->id));
        snprintf(f->name, sizeof(f->name), "Custom %d", g_appSettings.custom_gamma_count);
        f->red_pct = 100; f->green_pct = 75; f->blue_pct = 50; f->gamma_x100 = 100; f->invert = false;
        copy_str(g_expandedCustomGammaId, sizeof(g_expandedCustomGammaId), f->id);
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    rebuild_settings_page(false);
}

static void imp_on_cg_edit_toggle(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_CG_EDIT_BASE);
    if (idx < 0 || idx >= g_uiCustomGammaCount) return;
    if (strcmp(g_expandedCustomGammaId, g_uiCustomGammaIds[idx]) == 0) {
        g_expandedCustomGammaId[0] = '\0';
        settings_save_locked(&g_appSettings);
    } else {
        copy_str(g_expandedCustomGammaId, sizeof(g_expandedCustomGammaId), g_uiCustomGammaIds[idx]);
    }
    rebuild_settings_page(false);
}

static void imp_on_cg_rgb_slider(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    long tag = imsg0(sender, "tag");
    int ch = (tag >= TAG_CG_SL_GAMMA_BASE) ? 3 :
             (tag >= TAG_CG_SL_B_BASE) ? 2 :
             (tag >= TAG_CG_SL_G_BASE) ? 1 : 0;
    long base = (ch == 3) ? TAG_CG_SL_GAMMA_BASE :
                (ch == 2) ? TAG_CG_SL_B_BASE :
                (ch == 1) ? TAG_CG_SL_G_BASE : TAG_CG_SL_R_BASE;
    int idx = (int)(tag - base);
    if (idx < 0 || idx >= g_uiCustomGammaCount) return;
    int v = (int)imsg0(sender, "integerValue");
    if (ch == 3) { if (v < 50) v = 50; if (v > 300) v = 300; }
    else { if (v < 0) v = 0; if (v > 100) v = 100; }
    settings_lock();
    int cIdx = find_cg_idx_locked(g_uiCustomGammaIds[idx]);
    if (cIdx >= 0) {
        if (ch == 0) g_appSettings.custom_gammas[cIdx].red_pct = v;
        else if (ch == 1) g_appSettings.custom_gammas[cIdx].green_pct = v;
        else if (ch == 2) g_appSettings.custom_gammas[cIdx].blue_pct = v;
        else g_appSettings.custom_gammas[cIdx].gamma_x100 = v;
    }
    settings_unlock();
    if (g_uiCustomGammaValLabels[idx][ch]) {
        char vb[16]; snprintf(vb, sizeof(vb), "%d%%", v);
        vmsg1_id(g_uiCustomGammaValLabels[idx][ch], "setStringValue:", ns_str(vb));
    }
    refresh_custom_gamma_preview(idx);
    gamma_reapply_all_monitors();
}

static void imp_on_cg_invert(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_CG_INV_BASE);
    if (idx < 0 || idx >= g_uiCustomGammaCount) return;
    bool on = (imsg0(sender, "state") == AK_StateOn);
    settings_lock();
    int cIdx = find_cg_idx_locked(g_uiCustomGammaIds[idx]);
    if (cIdx >= 0) g_appSettings.custom_gammas[cIdx].invert = on;
    settings_unlock();
    settings_save_locked(&g_appSettings);
    refresh_custom_gamma_preview(idx);
    gamma_reapply_all_monitors();
}

static void imp_on_cg_delete(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_CG_DEL_BASE);
    if (idx < 0 || idx >= g_uiCustomGammaCount) return;
    settings_lock();
    int cIdx = find_cg_idx_locked(g_uiCustomGammaIds[idx]);
    if (cIdx >= 0) {
        memmove(&g_appSettings.custom_gammas[cIdx], &g_appSettings.custom_gammas[cIdx + 1],
                sizeof(CustomGammaFilter) * (size_t)(g_appSettings.custom_gamma_count - cIdx - 1));
        g_appSettings.custom_gamma_count--;
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    gamma_reapply_all_monitors();
    rebuild_settings_page(false);
}

static void imp_on_mon_filter_changed(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int monIdx = (int)(imsg0(sender, "tag") - TAG_SL_FILTER_BASE);
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    if (monIdx >= 0 && monIdx < g_uiMonCount && g_uiMonRows) {
        settings_lock();
        int mode = gamma_mode_from_popup_idx(sel, false, true, &g_appSettings);
        settings_unlock();
        brightness_set_monitor_gamma(g_uiMonRows[monIdx].hardware_id, mode, -1);
    }
}

static void imp_on_sys_filter_optin(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    bool on = (imsg0(sender, "state") == AK_StateOn);
    settings_lock();
    g_appSettings.enable_system_color_filters = on;
    settings_unlock();
    if (!on) sysfilter_restore_if_owned();
    settings_save_locked(&g_appSettings);
}

static int find_preset_idx_locked(const char *id) {
    for (int i = 0; i < g_appSettings.app_preset_count; i++) {
        if (strcmp(g_appSettings.app_presets[i].id, id) == 0) return i;
    }
    return -1;
}

static int find_sched_idx_locked(const char *id) {
    for (int i = 0; i < g_appSettings.schedule_count; i++) {
        if (strcmp(g_appSettings.schedules[i].id, id) == 0) return i;
    }
    return -1;
}

static void imp_on_add_preset(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    settings_lock();
    if (g_appSettings.app_preset_count < MAX_APP_PRESETS) {
        AppPresetRule *p = &g_appSettings.app_presets[g_appSettings.app_preset_count++];
        memset(p, 0, sizeof(*p));
        generate_rule_id(p->id, sizeof(p->id));
        copy_str(p->target_monitor_id, sizeof(p->target_monitor_id), "ALL");
        p->brightness = -1; p->contrast = -1; p->volume = -1;
        p->red = -1; p->green = -1; p->blue = -1;
        p->gamma_filter = -1;
        p->enabled = true;
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    rebuild_settings_page(false);
}

static void imp_on_preset_browse(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_PR_BROWSE_BASE);
    if (idx < 0 || idx >= g_uiPresetCount || !g_uiPresets) return;
    id panel = msg0(C("NSOpenPanel"), "openPanel");
    vmsg1_bool(panel, "setCanChooseFiles:", YES);
    vmsg1_bool(panel, "setCanChooseDirectories:", NO);
    vmsg1_bool(panel, "setAllowsMultipleSelection:", NO);
    vmsg1_id(panel, "setDirectoryURL:", msg1_id(C("NSURL"), "fileURLWithPath:", ns_str("/Applications")));
    vmsg1_id(panel, "setTitle:", ns_str("Choose Application"));
    if (imsg0(panel, "runModal") == AK_ModalOK) {
        id urls = msg0(panel, "URLs");
        id url = (umsg0(urls, "count") > 0) ? ((id (*)(id, SEL, unsigned long))(void *)objc_msgSend)(urls, S("objectAtIndex:"), 0) : nil;
        const char *path = ns_utf8(msg0(url, "path"));
        if (path && *path) {
            id bnd = msg1_id(C("NSBundle"), "bundleWithPath:", ns_str(path));
            const char *bid = bnd ? ns_utf8(msg0(bnd, "bundleIdentifier")) : "";
            const char *bname = ns_utf8(msg0(msg0(url, "lastPathComponent"), "stringByDeletingPathExtension"));
            if (bid && *bid) {
                settings_lock();
                int pIdx = find_preset_idx_locked(g_uiPresets[idx].id);
                if (pIdx >= 0) {
                    copy_str(g_appSettings.app_presets[pIdx].bundle_id, sizeof(g_appSettings.app_presets[pIdx].bundle_id), bid);
                    copy_str(g_appSettings.app_presets[pIdx].app_name, sizeof(g_appSettings.app_presets[pIdx].app_name),
                             (bname && *bname) ? bname : bid);
                }
                settings_unlock();
                settings_save_locked(&g_appSettings);
                rebuild_settings_page(false);
            }
        }
    }
}

static void imp_on_preset_running(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_PR_RUNNING_BASE);
    int sel = (int)imsg0(sender, "indexOfSelectedItem") - 1;
    if (idx < 0 || idx >= g_uiPresetCount || !g_uiPresets) return;
    if (sel >= 0 && sel < g_uiPresets[idx].run_count) {
        settings_lock();
        int pIdx = find_preset_idx_locked(g_uiPresets[idx].id);
        if (pIdx >= 0) {
            copy_str(g_appSettings.app_presets[pIdx].bundle_id, sizeof(g_appSettings.app_presets[pIdx].bundle_id),
                     g_uiPresets[idx].run_bundles[sel]);
            copy_str(g_appSettings.app_presets[pIdx].app_name, sizeof(g_appSettings.app_presets[pIdx].app_name),
                     g_uiPresets[idx].run_names[sel]);
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
        rebuild_settings_page(false);
    }
}

static void imp_on_preset_enable(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_PR_ENABLE_BASE);
    if (idx < 0 || idx >= g_uiPresetCount || !g_uiPresets) return;
    bool on = (imsg0(sender, "state") == AK_StateOn);
    settings_lock();
    int pIdx = find_preset_idx_locked(g_uiPresets[idx].id);
    if (pIdx >= 0) g_appSettings.app_presets[pIdx].enabled = on;
    settings_unlock();
    settings_save_locked(&g_appSettings);
}

static void imp_on_preset_target(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_PR_TARGET_BASE);
    long sel = imsg0(sender, "indexOfSelectedItem");
    if (idx >= 0 && idx < g_uiPresetCount && g_uiPresets && sel >= 0 && sel < g_uiPresets[idx].target_count) {
        settings_lock();
        int pIdx = find_preset_idx_locked(g_uiPresets[idx].id);
        if (pIdx >= 0) {
            copy_str(g_appSettings.app_presets[pIdx].target_monitor_id,
                     sizeof(g_appSettings.app_presets[pIdx].target_monitor_id),
                     g_uiPresets[idx].target_ids[sel]);
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
    }
}

static void imp_on_preset_gamma(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_PR_GAMMA_BASE);
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    if (idx >= 0 && idx >= 0 && idx < g_uiPresetCount && g_uiPresets) {
        settings_lock();
        int pIdx = find_preset_idx_locked(g_uiPresets[idx].id);
        if (pIdx >= 0) g_appSettings.app_presets[pIdx].gamma_filter = gamma_mode_from_popup_idx(sel, true, true, &g_appSettings);
        settings_unlock();
        settings_save_locked(&g_appSettings);
    }
}

static void imp_on_preset_ns(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_PR_NS_BASE);
    if (idx < 0 || idx >= g_uiPresetCount || !g_uiPresets) return;
    bool on = (imsg0(sender, "state") == AK_StateOn);
    settings_lock();
    int pIdx = find_preset_idx_locked(g_uiPresets[idx].id);
    if (pIdx >= 0) g_appSettings.app_presets[pIdx].disable_night_shift = on;
    settings_unlock();
    settings_save_locked(&g_appSettings);
}

static void imp_on_preset_delete(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_PR_DEL_BASE);
    if (idx < 0 || idx >= g_uiPresetCount || !g_uiPresets) return;
    settings_lock();
    int pIdx = find_preset_idx_locked(g_uiPresets[idx].id);
    if (pIdx >= 0) {
        memmove(&g_appSettings.app_presets[pIdx], &g_appSettings.app_presets[pIdx + 1],
                sizeof(AppPresetRule) * (size_t)(g_appSettings.app_preset_count - pIdx - 1));
        g_appSettings.app_preset_count--;
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    rebuild_settings_page(false);
}

static void imp_on_add_schedule(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    settings_lock();
    if (g_appSettings.schedule_count < MAX_SCHEDULE_RULES) {
        DdcScheduleRule *sc = &g_appSettings.schedules[g_appSettings.schedule_count++];
        memset(sc, 0, sizeof(*sc));
        generate_rule_id(sc->id, sizeof(sc->id));
        sc->hour = 21;
        sc->minute = 0;
        sc->days_mask = 0x7F;
        copy_str(sc->target_monitor_id, sizeof(sc->target_monitor_id), "ALL");
        sc->brightness = 30;
        sc->contrast = -1;
        sc->gamma_filter = -1;
        sc->enabled = true;
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    schedule_rearm_timer();
    rebuild_settings_page(false);
}

static void imp_on_sched_enable(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_SC_ENABLE_BASE);
    if (idx < 0 || idx >= g_uiSchedCount || !g_uiScheds) return;
    bool on = (imsg0(sender, "state") == AK_StateOn);
    settings_lock();
    int sIdx = find_sched_idx_locked(g_uiScheds[idx].id);
    if (sIdx >= 0) g_appSettings.schedules[sIdx].enabled = on;
    settings_unlock();
    settings_save_locked(&g_appSettings);
    schedule_rearm_timer();
}

static void imp_on_sched_target(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_SC_TARGET_BASE);
    long sel = imsg0(sender, "indexOfSelectedItem");
    if (idx >= 0 && idx < g_uiSchedCount && g_uiScheds && sel >= 0 && sel < g_uiScheds[idx].target_count) {
        settings_lock();
        int sIdx = find_sched_idx_locked(g_uiScheds[idx].id);
        if (sIdx >= 0) {
            copy_str(g_appSettings.schedules[sIdx].target_monitor_id,
                     sizeof(g_appSettings.schedules[sIdx].target_monitor_id),
                     g_uiScheds[idx].target_ids[sel]);
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
    }
}

static void imp_on_sched_gamma(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_SC_GAMMA_BASE);
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    if (idx >= 0 && idx < g_uiSchedCount && g_uiScheds) {
        settings_lock();
        int sIdx = find_sched_idx_locked(g_uiScheds[idx].id);
        if (sIdx >= 0) g_appSettings.schedules[sIdx].gamma_filter = gamma_mode_from_popup_idx(sel, true, true, &g_appSettings);
        settings_unlock();
        settings_save_locked(&g_appSettings);
    }
}

static void imp_on_sched_preset(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_SC_PRESET_BASE);
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    if (idx >= 0 && idx < g_uiSchedCount && g_uiScheds) {
        settings_lock();
        int sIdx = find_sched_idx_locked(g_uiScheds[idx].id);
        if (sIdx >= 0) {
            if (sel <= 0 || sel - 1 >= g_appSettings.app_preset_count) {
                g_appSettings.schedules[sIdx].preset_id[0] = '\0';
            } else {
                copy_str(g_appSettings.schedules[sIdx].preset_id, 64,
                         g_appSettings.app_presets[sel - 1].id);
            }
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
    }
}

static void imp_on_sched_delete(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_SC_DEL_BASE);
    if (idx < 0 || idx >= g_uiSchedCount || !g_uiScheds) return;
    settings_lock();
    int sIdx = find_sched_idx_locked(g_uiScheds[idx].id);
    if (sIdx >= 0) {
        memmove(&g_appSettings.schedules[sIdx], &g_appSettings.schedules[sIdx + 1],
                sizeof(DdcScheduleRule) * (size_t)(g_appSettings.schedule_count - sIdx - 1));
        g_appSettings.schedule_count--;
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    schedule_rearm_timer();
    rebuild_settings_page(false);
}

static int find_trigger_idx_locked(const char *id) {
    for (int i = 0; i < g_appSettings.trigger_count; i++) {
        if (strcmp(g_appSettings.triggers[i].id, id) == 0) return i;
    }
    return -1;
}

static void imp_on_add_trigger(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    settings_lock();
    if (g_appSettings.trigger_count < MAX_PRESET_TRIGGERS) {
        PresetTrigger *t = &g_appSettings.triggers[g_appSettings.trigger_count++];
        memset(t, 0, sizeof(*t));
        generate_rule_id(t->id, 64);
        if (g_appSettings.app_preset_count > 0) copy_str(t->preset_id, 64, g_appSettings.app_presets[0].id);
        t->type = 0;
        t->hour = 21; t->minute = 0; t->days_mask = 0x7F;
        t->enabled = true;
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    rebuild_settings_page(false);
}

static void imp_on_trigger_preset(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_TR_PRESET_BASE);
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    if (idx < 0 || idx >= g_uiTriggerCount || !g_uiTriggers) return;
    settings_lock();
    int tIdx = find_trigger_idx_locked(g_uiTriggers[idx].id);
    if (tIdx >= 0 && sel >= 0 && sel < g_appSettings.app_preset_count) {
        copy_str(g_appSettings.triggers[tIdx].preset_id, 64, g_appSettings.app_presets[sel].id);
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
}

static void imp_on_trigger_type(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_TR_TYPE_BASE);
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    if (idx < 0 || idx >= g_uiTriggerCount || !g_uiTriggers) return;
    settings_lock();
    int tIdx = find_trigger_idx_locked(g_uiTriggers[idx].id);
    if (tIdx >= 0) g_appSettings.triggers[tIdx].type = (sel == 1) ? 1 : 0;
    settings_unlock();
    settings_save_locked(&g_appSettings);
    schedule_rearm_timer();
    rebuild_settings_page(false);
}

static void imp_on_trigger_browse(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_TR_BROWSE_BASE);
    if (idx < 0 || idx >= g_uiTriggerCount || !g_uiTriggers) return;
    id panel = msg0(C("NSOpenPanel"), "openPanel");
    vmsg1_bool(panel, "setCanChooseFiles:", YES);
    vmsg1_bool(panel, "setCanChooseDirectories:", NO);
    vmsg1_bool(panel, "setAllowsMultipleSelection:", NO);
    vmsg1_id(panel, "setDirectoryURL:", msg1_id(C("NSURL"), "fileURLWithPath:", ns_str("/Applications")));
    if (imsg0(panel, "runModal") == AK_ModalOK) {
        id urls = msg0(panel, "URLs");
        id url = (umsg0(urls, "count") > 0) ? ((id (*)(id, SEL, unsigned long))(void *)objc_msgSend)(urls, S("objectAtIndex:"), 0) : nil;
        const char *path = ns_utf8(msg0(url, "path"));
        if (path && *path) {
            id bnd = msg1_id(C("NSBundle"), "bundleWithPath:", ns_str(path));
            const char *bid = bnd ? ns_utf8(msg0(bnd, "bundleIdentifier")) : "";
            const char *bname = ns_utf8(msg0(msg0(url, "lastPathComponent"), "stringByDeletingPathExtension"));
            if (bid && *bid) {
                settings_lock();
                int tIdx = find_trigger_idx_locked(g_uiTriggers[idx].id);
                if (tIdx >= 0) {
                    copy_str(g_appSettings.triggers[tIdx].bundle_id, 128, bid);
                    copy_str(g_appSettings.triggers[tIdx].app_name, 128, (bname && *bname) ? bname : bid);
                }
                settings_unlock();
                settings_save_locked(&g_appSettings);
                rebuild_settings_page(false);
            }
        }
    }
}

static void imp_on_trigger_running(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_TR_RUNNING_BASE);
    int sel = (int)imsg0(sender, "indexOfSelectedItem") - 1;
    if (idx < 0 || idx >= g_uiTriggerCount || !g_uiTriggers) return;
    if (sel >= 0 && sel < g_uiTriggers[idx].run_count) {
        settings_lock();
        int tIdx = find_trigger_idx_locked(g_uiTriggers[idx].id);
        if (tIdx >= 0) {
            copy_str(g_appSettings.triggers[tIdx].bundle_id, 128, g_uiTriggers[idx].run_bundles[sel]);
            copy_str(g_appSettings.triggers[tIdx].app_name, 128, g_uiTriggers[idx].run_names[sel]);
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
        rebuild_settings_page(false);
    }
}

static void imp_on_trigger_enable(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_TR_ENABLE_BASE);
    if (idx < 0 || idx >= g_uiTriggerCount || !g_uiTriggers) return;
    bool on = (imsg0(sender, "state") == AK_StateOn);
    settings_lock();
    int tIdx = find_trigger_idx_locked(g_uiTriggers[idx].id);
    if (tIdx >= 0) g_appSettings.triggers[tIdx].enabled = on;
    settings_unlock();
    settings_save_locked(&g_appSettings);
    schedule_rearm_timer();
}

static void imp_on_trigger_delete(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_TR_DEL_BASE);
    if (idx < 0 || idx >= g_uiTriggerCount || !g_uiTriggers) return;
    settings_lock();
    int tIdx = find_trigger_idx_locked(g_uiTriggers[idx].id);
    if (tIdx >= 0) {
        memmove(&g_appSettings.triggers[tIdx], &g_appSettings.triggers[tIdx + 1],
                sizeof(PresetTrigger) * (size_t)(g_appSettings.trigger_count - tIdx - 1));
        g_appSettings.trigger_count--;
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    schedule_rearm_timer();
    rebuild_settings_page(false);
}

static void imp_on_app_activated(id self, SEL _cmd, id note) {
    (void)self; (void)_cmd;
    if (!note) return;
    id ui = msg0(note, "userInfo");
    id ra = ui ? msg1_id(ui, "objectForKey:", ns_str("NSWorkspaceApplicationKey")) : nil;
    const char *bid = ra ? ns_utf8(msg0(ra, "bundleIdentifier")) : "";
    if (bid && *bid) {
        app_preset_on_app_activated(bid);
    }
}

static void imp_on_mon_slider(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    if (g_suppressUiEvents) return;
    int idx = (int)(imsg0(sender, "tag") - TAG_MON_SLIDER_BASE);
    if (idx >= 0 && idx < g_uiMonCount && g_uiMonRows) {
        int val = (int)imsg0(sender, "integerValue");
        brightness_set_by_hardware_id(g_uiMonRows[idx].hardware_id, val);
    }
}

static void imp_on_refresh(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    brightness_request_refresh();
}

static void open_settings_async_cb(void *ctx) {
    (void)ctx;
    settings_ui_show();
}

static void imp_on_open_settings(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    dispatch_async_f(dispatch_get_main_queue(), NULL, open_settings_async_cb);
}

static void imp_on_tab_changed(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    long seg = imsg0(sender, "selectedSegment");
    if (seg >= 0 && seg <= 4 && seg != g_activeTab) {
        g_activeTab = (int)seg;
        rebuild_settings_page(true);
    }
}

static void imp_on_remove_offline(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_MON_REMOVE_BASE);
    if (idx >= 0 && idx < g_uiMonCount && g_uiMonRows) {
        brightness_forget_monitor(g_uiMonRows[idx].hardware_id);
        rebuild_settings_page(false);
    }
}

static void imp_on_add_hotkey(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    settings_lock();
    if (g_appSettings.shortcut_count < MAX_SHORTCUT_RULES) {
        BrightnessShortcutRule *r = &g_appSettings.shortcuts[g_appSettings.shortcut_count++];
        memset(r, 0, sizeof(*r));
        generate_rule_id(r->id, sizeof(r->id));
        copy_str(r->target_monitor_id, sizeof(r->target_monitor_id), "ALL");
        r->feature = DDC_FEATURE_BRIGHTNESS;
        r->action = SHORTCUT_INCREASE;
        r->value = 10;
        copy_str(r->unit, sizeof(r->unit), "%");
        r->enabled = true;
    }
    settings_unlock();
    settings_save_locked(&g_appSettings);
    hotkeys_reload();
    rebuild_settings_page(false);
}

static int find_rule_idx_locked(const char *rule_id) {
    for (int i = 0; i < g_appSettings.shortcut_count; i++) {
        if (strcmp(g_appSettings.shortcuts[i].id, rule_id) == 0) return i;
    }
    return -1;
}

static void imp_on_clear_hk(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_CLEAR_BASE);
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
        if (g_uiCards[idx].recorder) {
            HotkeyBoxState *st = hkbox_state(g_uiCards[idx].recorder);
            if (st) st->accel[0] = '\0';
            vmsg1_bool(g_uiCards[idx].recorder, "setNeedsDisplay:", YES);
        }
        apply_recorded_accel(g_uiCards[idx].rule_id, "");
    }
}

static void imp_on_delete_hk(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_DELETE_BASE);
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
        const char *rid = g_uiCards[idx].rule_id;
        settings_lock();
        int rIdx = find_rule_idx_locked(rid);
        if (rIdx >= 0) {
            memmove(&g_appSettings.shortcuts[rIdx], &g_appSettings.shortcuts[rIdx + 1],
                    sizeof(BrightnessShortcutRule) * (size_t)(g_appSettings.shortcut_count - rIdx - 1));
            g_appSettings.shortcut_count--;
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
        hotkeys_reload();
        rebuild_settings_page(false);
    }
}

static void imp_on_toggle_rule(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_ENABLE_BASE);
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
        bool chk = (imsg0(sender, "state") == AK_StateOn);
        settings_lock();
        int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
        if (rIdx >= 0) g_appSettings.shortcuts[rIdx].enabled = chk;
        settings_unlock();
        settings_save_locked(&g_appSettings);
        hotkeys_reload();
        update_card_status_lbl(&g_uiCards[idx]);
    }
}

static void imp_on_rule_feature(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_FEATURE_BASE);
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
        int sel = (int)imsg0(sender, "indexOfSelectedItem");
        if (sel < 0 || sel > 8) return;
        settings_lock();
        int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
        if (rIdx >= 0) {
            BrightnessShortcutRule *r = &g_appSettings.shortcuts[rIdx];
            r->feature = (DdcFeatureType)sel;
            if (r->feature == DDC_FEATURE_POWER_MODE) {
                if (r->action != SHORTCUT_SET_TO && r->action != SHORTCUT_TOGGLE) r->action = SHORTCUT_SET_TO;
                if (r->value < 1 || r->value > 5) r->value = 4;
            } else if (r->feature == DDC_FEATURE_MUTE) {
                if (r->action != SHORTCUT_SET_TO && r->action != SHORTCUT_TOGGLE) r->action = SHORTCUT_TOGGLE;
                if (r->value != 1 && r->value != 2) r->value = 1;
            } else if (r->feature == DDC_FEATURE_INPUT) {
                r->action = SHORTCUT_SET_TO;
                if (r->value <= 0 || r->value > 65535) r->value = 27;
            } else {
                if (r->action == SHORTCUT_TOGGLE) r->action = SHORTCUT_SET_TO;
                if (r->action != SHORTCUT_SET_TO && r->value < 1) r->value = 10;
                if (r->value > 100) r->value = 100;
            }
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
        hotkeys_reload();
        rebuild_settings_page(false);
    }
}

static void imp_on_rule_target(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_TARGET_BASE);
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
        long sel = imsg0(sender, "indexOfSelectedItem");
        if (sel >= 0 && sel < g_uiCards[idx].target_count) {
            settings_lock();
            int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
            if (rIdx >= 0) {
                copy_str(g_appSettings.shortcuts[rIdx].target_monitor_id,
                         sizeof(g_appSettings.shortcuts[rIdx].target_monitor_id),
                         g_uiCards[idx].target_ids[sel]);
            }
            settings_unlock();
            settings_save_locked(&g_appSettings);
            hotkeys_reload();
        }
    }
}

static void imp_on_rule_action(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_ACTION_BASE);
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
        int sel = (int)imsg0(sender, "indexOfSelectedItem");
        bool need_rebuild = false;
        settings_lock();
        int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
        if (rIdx >= 0) {
            BrightnessShortcutRule *r = &g_appSettings.shortcuts[rIdx];
            if (r->feature == DDC_FEATURE_POWER_MODE) {
                r->action = (sel == 1) ? SHORTCUT_TOGGLE : SHORTCUT_SET_TO;
                if (g_uiCards[idx].powerPop) vmsg1_bool(g_uiCards[idx].powerPop, "setEnabled:", r->action == SHORTCUT_SET_TO);
            } else if (r->feature == DDC_FEATURE_MUTE) {
                r->action = (sel == 1) ? SHORTCUT_SET_TO : SHORTCUT_TOGGLE;
                if (g_uiCards[idx].mutePop) vmsg1_bool(g_uiCards[idx].mutePop, "setEnabled:", r->action == SHORTCUT_SET_TO);
            } else if (sel >= 0 && sel <= 2) {
                r->action = (ShortcutAction)sel;
                if (r->action != SHORTCUT_SET_TO && r->value < 1) {
                    r->value = 1;
                    need_rebuild = true;
                }
                if (g_uiCards[idx].stepper) {
                    vmsg1_dbl(g_uiCards[idx].stepper, "setMinValue:", (r->action == SHORTCUT_SET_TO) ? 0.0 : 1.0);
                }
            }
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
        hotkeys_reload();
        if (need_rebuild) rebuild_settings_page(false);
    }
}

static void imp_on_rule_stepper(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_STEPPER_BASE);
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
        int v = (int)imsg0(sender, "integerValue");
        settings_lock();
        int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
        if (rIdx >= 0) {
            int minV = (g_appSettings.shortcuts[rIdx].action == SHORTCUT_SET_TO) ? 0 : 1;
            if (v < minV) v = minV;
            if (v > 100) v = 100;
            g_appSettings.shortcuts[rIdx].value = v;
        }
        settings_unlock();
        if (g_uiCards[idx].valField) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d", v);
            vmsg1_id(g_uiCards[idx].valField, "setStringValue:", ns_str(buf));
        }
        settings_save_locked(&g_appSettings);
    }
}

static void imp_on_rule_unit(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_UNIT_BASE);
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
        bool pts = (imsg0(sender, "indexOfSelectedItem") == 1);
        settings_lock();
        int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
        if (rIdx >= 0) {
            copy_str(g_appSettings.shortcuts[rIdx].unit, sizeof(g_appSettings.shortcuts[rIdx].unit),
                     pts ? "pts" : "%");
        }
        settings_unlock();
        settings_save_locked(&g_appSettings);
    }
}

static void imp_on_rule_power(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_POWER_BASE);
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
        int sel = (int)imsg0(sender, "indexOfSelectedItem");
        if (sel >= 0 && sel <= 4) {
            settings_lock();
            int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
            if (rIdx >= 0) g_appSettings.shortcuts[rIdx].value = sel + 1;
            settings_unlock();
            settings_save_locked(&g_appSettings);
        }
    }
}

static void imp_on_rule_mute(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_MUTE_BASE);
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
        int sel = (int)imsg0(sender, "indexOfSelectedItem");
        settings_lock();
        int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
        if (rIdx >= 0) g_appSettings.shortcuts[rIdx].value = (sel == 1) ? 2 : 1;
        settings_unlock();
        settings_save_locked(&g_appSettings);
    }
}

static void imp_on_rule_input_preset(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    static const int codes[] = { 0, 15, 16, 17, 18, 27 };
    int idx = (int)(imsg0(sender, "tag") - TAG_HK_INPUT_PRE_BASE);
    int sel = (int)imsg0(sender, "indexOfSelectedItem");
    if (idx >= 0 && idx < g_uiCardCount && g_uiCards && sel >= 1 && sel <= 5) {
        int code = codes[sel];
        settings_lock();
        int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
        if (rIdx >= 0) g_appSettings.shortcuts[rIdx].value = code;
        settings_unlock();
        if (g_uiCards[idx].valField) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d", code);
            vmsg1_id(g_uiCards[idx].valField, "setStringValue:", ns_str(buf));
        }
        vmsg1_int(sender, "selectItemAtIndex:", 0);
        settings_save_locked(&g_appSettings);
    }
}

/* TextField Delegate: Nickname & Numeric Value editing */
static void imp_text_did_change(id self, SEL _cmd, id note) {
    (void)self; (void)_cmd;
    if (g_suppressUiEvents || !note) return;
    id tf = msg0(note, "object");
    if (!tf) return;
    long tag = imsg0(tf, "tag");

    if (tag >= TAG_MON_NICK_BASE && tag < TAG_MON_NICK_BASE + MAX_KNOWN_MONITORS) {
        int idx = (int)(tag - TAG_MON_NICK_BASE);
        if (idx >= 0 && idx < g_uiMonCount && g_uiMonRows) {
            const char *txt = ns_utf8(msg0(tf, "stringValue"));
            if (brightness_set_nickname(g_uiMonRows[idx].hardware_id, txt)) {
                sync_target_popups_in_place();
            }
        }
    } else if (tag >= TAG_HK_VAL_BASE && tag < TAG_HK_VAL_BASE + MAX_SHORTCUT_RULES) {
        int idx = (int)(tag - TAG_HK_VAL_BASE);
        if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
            const char *txt = ns_utf8(msg0(tf, "stringValue"));
            if (!*txt) return;
            int v = atoi(txt);
            settings_lock();
            int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
            if (rIdx >= 0) {
                BrightnessShortcutRule *r = &g_appSettings.shortcuts[rIdx];
                int minV = (r->feature == DDC_FEATURE_INPUT || r->action == SHORTCUT_SET_TO) ? 0 : 1;
                int maxV = (r->feature == DDC_FEATURE_INPUT) ? 65535 : 100;
                if (v < minV) v = minV;
                if (v > maxV) v = maxV;
                r->value = v;
                if (g_uiCards[idx].stepper) vmsg1_int(g_uiCards[idx].stepper, "setIntegerValue:", v);
            }
            settings_unlock();
        }
    } else if (tag >= TAG_CG_R_BASE && tag < TAG_CG_GAMMA_BASE + MAX_CUSTOM_GAMMA_FILTERS) {
        int base = (tag >= TAG_CG_GAMMA_BASE) ? TAG_CG_GAMMA_BASE :
                   (tag >= TAG_CG_B_BASE) ? TAG_CG_B_BASE :
                   (tag >= TAG_CG_G_BASE) ? TAG_CG_G_BASE : TAG_CG_R_BASE;
        int idx = (int)(tag - base);
        if (idx >= 0 && idx < g_uiCustomGammaCount) {
            const char *txt = ns_utf8(msg0(tf, "stringValue"));
            if (!txt || !*txt) return;
            int v = atoi(txt);
            if (base == TAG_CG_GAMMA_BASE) { if (v < 50) v = 50; if (v > 300) v = 300; }
            else { if (v < 0) v = 0; if (v > 100) v = 100; }
            settings_lock();
            int cIdx = find_cg_idx_locked(g_uiCustomGammaIds[idx]);
            if (cIdx >= 0) {
                CustomGammaFilter *f = &g_appSettings.custom_gammas[cIdx];
                if (base == TAG_CG_R_BASE) f->red_pct = v;
                else if (base == TAG_CG_G_BASE) f->green_pct = v;
                else if (base == TAG_CG_B_BASE) f->blue_pct = v;
                else f->gamma_x100 = v;
            }
            settings_unlock();
            refresh_custom_gamma_preview(idx);
        }
    }
}

static void imp_text_did_end(id self, SEL _cmd, id note) {
    (void)self; (void)_cmd;
    if (g_suppressUiEvents || !note) return;
    id tf = msg0(note, "object");
    if (!tf) return;
    long tag = imsg0(tf, "tag");

    if (tag >= TAG_MON_NICK_BASE && tag < TAG_MON_NICK_BASE + MAX_KNOWN_MONITORS) {
        settings_save_locked(&g_appSettings);
        update_tray_pill_icon(true);
    } else if (tag >= TAG_HK_VAL_BASE && tag < TAG_HK_VAL_BASE + MAX_SHORTCUT_RULES) {
        int idx = (int)(tag - TAG_HK_VAL_BASE);
        if (idx >= 0 && idx < g_uiCardCount && g_uiCards) {
            int v = (int)imsg0(tf, "integerValue");
            settings_lock();
            int rIdx = find_rule_idx_locked(g_uiCards[idx].rule_id);
            if (rIdx >= 0) {
                BrightnessShortcutRule *r = &g_appSettings.shortcuts[rIdx];
                int minV = (r->feature == DDC_FEATURE_INPUT || r->action == SHORTCUT_SET_TO) ? 0 : 1;
                int maxV = (r->feature == DDC_FEATURE_INPUT) ? 65535 : 100;
                if (v < minV) v = minV;
                if (v > maxV) v = maxV;
                r->value = v;
                char buf[16];
                snprintf(buf, sizeof(buf), "%d", v);
                vmsg1_id(tf, "setStringValue:", ns_str(buf));
                if (g_uiCards[idx].stepper) vmsg1_int(g_uiCards[idx].stepper, "setIntegerValue:", v);
            }
            settings_unlock();
            settings_save_locked(&g_appSettings);
        }
    } else if (tag == 203) {
        int ms = (int)imsg0(tf, "integerValue");
        if (ms < 1) ms = 1;
        if (ms > DDC_READ_WAIT_MAX_MS) ms = DDC_READ_WAIT_MAX_MS;
        settings_lock();
        g_appSettings.ddc_read_wait_ms = ms;
        settings_unlock();
        ddcReadWait = (useconds_t)(ms * 1000);
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", ms);
        vmsg1_id(tf, "setStringValue:", ns_str(buf));
        if (g_genWaitStepper) vmsg1_int(g_genWaitStepper, "setIntegerValue:", ms);
        settings_save_locked(&g_appSettings);
    } else if ((tag >= TAG_PR_BRI_BASE && tag < TAG_PR_BRI_BASE + MAX_APP_PRESETS) ||
               (tag >= TAG_PR_CON_BASE && tag < TAG_PR_CON_BASE + MAX_APP_PRESETS)) {
        bool isBri = (tag < TAG_PR_CON_BASE);
        int idx = (int)(tag - (isBri ? TAG_PR_BRI_BASE : TAG_PR_CON_BASE));
        if (idx >= 0 && idx < g_uiPresetCount && g_uiPresets) {
            const char *txt = ns_utf8(msg0(tf, "stringValue"));
            int v = (txt && *txt) ? clamp_opt_pct(atoi(txt)) : -1;
            settings_lock();
            int pIdx = find_preset_idx_locked(g_uiPresets[idx].id);
            if (pIdx >= 0) {
                if (isBri) g_appSettings.app_presets[pIdx].brightness = v;
                else g_appSettings.app_presets[pIdx].contrast = v;
            }
            settings_unlock();
            char buf[16];
            format_opt_pct(v, buf, sizeof(buf));
            vmsg1_id(tf, "setStringValue:", ns_str(buf));
            settings_save_locked(&g_appSettings);
        }
    } else if (tag >= TAG_SC_TIME_BASE && tag < TAG_SC_TIME_BASE + MAX_SCHEDULE_RULES) {
        int idx = (int)(tag - TAG_SC_TIME_BASE);
        if (idx >= 0 && idx < g_uiSchedCount && g_uiScheds) {
            const char *txt = ns_utf8(msg0(tf, "stringValue"));
            int hr = 0, mn = 0;
            if (txt && sscanf(txt, "%d:%d", &hr, &mn) == 2 && hr >= 0 && hr <= 23 && mn >= 0 && mn <= 59) {
                settings_lock();
                int sIdx = find_sched_idx_locked(g_uiScheds[idx].id);
                if (sIdx >= 0) {
                    g_appSettings.schedules[sIdx].hour = hr;
                    g_appSettings.schedules[sIdx].minute = mn;
                }
                settings_unlock();
                char buf[16];
                snprintf(buf, sizeof(buf), "%02d:%02d", hr, mn);
                vmsg1_id(tf, "setStringValue:", ns_str(buf));
                settings_save_locked(&g_appSettings);
                schedule_rearm_timer();
            }
        }
    } else if ((tag >= TAG_SC_BRI_BASE && tag < TAG_SC_BRI_BASE + MAX_SCHEDULE_RULES) ||
               (tag >= TAG_SC_CON_BASE && tag < TAG_SC_CON_BASE + MAX_SCHEDULE_RULES)) {
        bool isBri = (tag < TAG_SC_CON_BASE);
        int idx = (int)(tag - (isBri ? TAG_SC_BRI_BASE : TAG_SC_CON_BASE));
        if (idx >= 0 && idx < g_uiSchedCount && g_uiScheds) {
            const char *txt = ns_utf8(msg0(tf, "stringValue"));
            int v = (txt && *txt) ? clamp_opt_pct(atoi(txt)) : -1;
            settings_lock();
            int sIdx = find_sched_idx_locked(g_uiScheds[idx].id);
            if (sIdx >= 0) {
                if (isBri) g_appSettings.schedules[sIdx].brightness = v;
                else g_appSettings.schedules[sIdx].contrast = v;
            }
            settings_unlock();
            char buf[16];
            format_opt_pct(v, buf, sizeof(buf));
            vmsg1_id(tf, "setStringValue:", ns_str(buf));
            settings_save_locked(&g_appSettings);
        }
    } else if (tag >= TAG_CG_NAME_BASE && tag < TAG_CG_NAME_BASE + MAX_CUSTOM_GAMMA_FILTERS) {
        int idx = (int)(tag - TAG_CG_NAME_BASE);
        if (idx >= 0 && idx < g_uiCustomGammaCount) {
            const char *txt = ns_utf8(msg0(tf, "stringValue"));
            settings_lock();
            int cIdx = find_cg_idx_locked(g_uiCustomGammaIds[idx]);
            if (cIdx >= 0 && txt && *txt) copy_str(g_appSettings.custom_gammas[cIdx].name, 48, txt);
            settings_unlock();
            settings_save_locked(&g_appSettings);
            refresh_custom_gamma_preview(idx);
        }
    } else if (tag >= TAG_CG_R_BASE && tag < TAG_CG_GAMMA_BASE + MAX_CUSTOM_GAMMA_FILTERS) {
        int base = (tag >= TAG_CG_GAMMA_BASE) ? TAG_CG_GAMMA_BASE :
                   (tag >= TAG_CG_B_BASE) ? TAG_CG_B_BASE :
                   (tag >= TAG_CG_G_BASE) ? TAG_CG_G_BASE : TAG_CG_R_BASE;
        int idx = (int)(tag - base);
        if (idx >= 0 && idx < g_uiCustomGammaCount) {
            int v = (int)imsg0(tf, "integerValue");
            if (base == TAG_CG_GAMMA_BASE) { if (v < 50) v = 50; if (v > 300) v = 300; }
            else { if (v < 0) v = 0; if (v > 100) v = 100; }
            settings_lock();
            int cIdx = find_cg_idx_locked(g_uiCustomGammaIds[idx]);
            if (cIdx >= 0) {
                CustomGammaFilter *f = &g_appSettings.custom_gammas[cIdx];
                if (base == TAG_CG_R_BASE) f->red_pct = v;
                else if (base == TAG_CG_G_BASE) f->green_pct = v;
                else if (base == TAG_CG_B_BASE) f->blue_pct = v;
                else f->gamma_x100 = v;
            }
            settings_unlock();
            char buf[16]; snprintf(buf, sizeof(buf), "%d", v);
            vmsg1_id(tf, "setStringValue:", ns_str(buf));
            settings_save_locked(&g_appSettings);
            refresh_custom_gamma_preview(idx);
            gamma_reapply_all_monitors();
        }
    } else if (tag >= TAG_PR_NAME_BASE && tag < TAG_PR_NAME_BASE + MAX_APP_PRESETS) {
        int idx = (int)(tag - TAG_PR_NAME_BASE);
        if (idx >= 0 && idx < g_uiPresetCount && g_uiPresets) {
            const char *txt = ns_utf8(msg0(tf, "stringValue"));
            settings_lock();
            int pIdx = find_preset_idx_locked(g_uiPresets[idx].id);
            if (pIdx >= 0 && txt) copy_str(g_appSettings.app_presets[pIdx].app_name, 128, txt);
            settings_unlock();
            settings_save_locked(&g_appSettings);
        }
    } else if (tag >= TAG_TR_TIME_BASE && tag < TAG_TR_TIME_BASE + MAX_PRESET_TRIGGERS) {
        int idx = (int)(tag - TAG_TR_TIME_BASE);
        if (idx >= 0 && idx < g_uiTriggerCount && g_uiTriggers) {
            const char *txt = ns_utf8(msg0(tf, "stringValue"));
            int hr = 0, mn = 0;
            if (txt && sscanf(txt, "%d:%d", &hr, &mn) == 2 && hr >= 0 && hr <= 23 && mn >= 0 && mn <= 59) {
                settings_lock();
                int tIdx = find_trigger_idx_locked(g_uiTriggers[idx].id);
                if (tIdx >= 0) { g_appSettings.triggers[tIdx].hour = hr; g_appSettings.triggers[tIdx].minute = mn; }
                settings_unlock();
                char buf[16]; snprintf(buf, sizeof(buf), "%02d:%02d", hr, mn);
                vmsg1_id(tf, "setStringValue:", ns_str(buf));
                settings_save_locked(&g_appSettings);
                schedule_rearm_timer();
            }
        }
    }

    if (g_pendingUiRebuild && !ui_is_editing_or_recording()) {
        g_pendingUiRebuild = false;
        dispatch_ui_sync(NULL, 0, true);
    }
}

/* General & Backup Handlers */
static void imp_on_login_chk(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    bool chk = (imsg0(sender, "state") == AK_StateOn);
    startup_set(chk);
    settings_lock();
    g_appSettings.start_on_login = chk;
    settings_unlock();
    settings_save_locked(&g_appSettings);
}

static void imp_on_ddc_wait_stepper(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd;
    int ms = (int)imsg0(sender, "integerValue");
    if (ms < 1) ms = 1;
    if (ms > DDC_READ_WAIT_MAX_MS) ms = DDC_READ_WAIT_MAX_MS;
    settings_lock();
    g_appSettings.ddc_read_wait_ms = ms;
    settings_unlock();
    ddcReadWait = (useconds_t)(ms * 1000);
    if (g_genWaitField) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", ms);
        vmsg1_id(g_genWaitField, "setStringValue:", ns_str(buf));
    }
    settings_save_locked(&g_appSettings);
}

static void imp_on_export(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    id panel = msg0(C("NSSavePanel"), "savePanel");
    vmsg1_id(panel, "setNameFieldStringValue:", ns_str("m1ddc_gui_preferences.json"));
    vmsg1_id(panel, "setTitle:", ns_str("Export Preferences"));
    if (imsg0(panel, "runModal") == AK_ModalOK) {
        id url = msg0(panel, "URL");
        const char *path = ns_utf8(msg0(url, "path"));
        AppSettings *snap = (AppSettings *)malloc(sizeof(AppSettings));
        if (snap) {
            settings_lock();
            *snap = g_appSettings;
            settings_unlock();
            bool ok = settings_export_to_file(snap, path);
            free(snap);
            if (g_genStatusLbl) {
                vmsg1_id(g_genStatusLbl, "setStringValue:",
                         ns_str(ok ? "Preferences exported successfully." : "Failed to export file."));
                vmsg1_id(g_genStatusLbl, "setTextColor:",
                         msg0(C("NSColor"), ok ? "systemGreenColor" : "systemRedColor"));
            }
        }
    }
}

static void imp_on_import(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    id panel = msg0(C("NSOpenPanel"), "openPanel");
    vmsg1_bool(panel, "setCanChooseFiles:", YES);
    vmsg1_bool(panel, "setCanChooseDirectories:", NO);
    vmsg1_bool(panel, "setAllowsMultipleSelection:", NO);
    vmsg1_id(panel, "setTitle:", ns_str("Import Preferences"));
    if (imsg0(panel, "runModal") == AK_ModalOK) {
        id urls = msg0(panel, "URLs");
        id url = (umsg0(urls, "count") > 0) ? ((id (*)(id, SEL, unsigned long))(void *)objc_msgSend)(urls, S("objectAtIndex:"), 0) : nil;
        const char *path = ns_utf8(msg0(url, "path"));
        AppSettings *imp = (AppSettings *)malloc(sizeof(AppSettings));
        if (!imp) return;
        char err[256] = "";
        if (!settings_import_from_file(path, imp, err, sizeof(err))) {
            free(imp);
            if (g_genStatusLbl) {
                vmsg1_id(g_genStatusLbl, "setStringValue:", ns_str(err[0] ? err : "Import failed."));
                vmsg1_id(g_genStatusLbl, "setTextColor:", msg0(C("NSColor"), "systemRedColor"));
            }
            return;
        }
        settings_lock();
        g_appSettings = *imp;
        settings_unlock();
        ddcReadWait = (useconds_t)(imp->ddc_read_wait_ms * 1000);
        startup_set(imp->start_on_login);
        settings_save(imp);
        free(imp);
        brightness_refresh_monitors_internal(NULL);
        hotkeys_reload();
        schedule_rearm_timer();
        rebuild_settings_page(false);
        update_tray_pill_icon(true);
        if (g_genStatusLbl) {
            vmsg1_id(g_genStatusLbl, "setStringValue:", ns_str("Preferences imported and applied."));
            vmsg1_id(g_genStatusLbl, "setTextColor:", msg0(C("NSColor"), "systemGreenColor"));
        }
    }
}

static void imp_on_reset(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    id alert = msg0(msg0(C("NSAlert"), "alloc"), "init");
    vmsg1_id(alert, "setMessageText:", ns_str("Reset All Preferences?"));
    vmsg1_id(alert, "setInformativeText:",
             ns_str("This clears all saved monitor nicknames and keyboard shortcuts."));
    vmsg1_uint(alert, "setAlertStyle:", AK_AlertWarning);
    vmsg1_id(alert, "addButtonWithTitle:", ns_str("Reset"));
    vmsg1_id(alert, "addButtonWithTitle:", ns_str("Cancel"));
    long resp = imsg0(alert, "runModal");
    vmsg0(alert, "release");
    if (resp != AK_AlertFirstBtn) return;

    settings_lock();
    settings_get_default(&g_appSettings);
    settings_unlock();
    ddcReadWait = (useconds_t)(g_appSettings.ddc_read_wait_ms * 1000);
    startup_set(false);
    settings_save_locked(&g_appSettings);
    sysfilter_restore_if_owned();
    nightshift_restore_if_owned();
    brightness_refresh_monitors_internal(NULL);
    hotkeys_reload();
    schedule_rearm_timer();
    rebuild_settings_page(false);
    update_tray_pill_icon(true);
    if (g_genStatusLbl) {
        vmsg1_id(g_genStatusLbl, "setStringValue:", ns_str("All preferences reset to defaults."));
        vmsg1_id(g_genStatusLbl, "setTextColor:", msg0(C("NSColor"), "systemGreenColor"));
    }
}

static void imp_on_open_folder(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    id ws = msg0(C("NSWorkspace"), "sharedWorkspace");
    char path[1024];
    settings_get_path(path, sizeof(path));
    if (access(path, F_OK) == 0) {
        id url = msg1_id(C("NSURL"), "fileURLWithPath:", ns_str(path));
        id arr = msg1_id(C("NSArray"), "arrayWithObject:", url);
        vmsg1_id(ws, "activateFileViewerSelectingURLs:", arr);
    } else {
        id url = msg1_id(C("NSURL"), "fileURLWithPath:", ns_str(get_app_support_dir()));
        vmsg1_id(ws, "openURL:", url);
    }
}

/* Window & App Lifecycle Delegates */
static void imp_window_will_close(id self, SEL _cmd, id note) {
    (void)self; (void)_cmd; (void)note;
    hotkeys_suspend(false);
    settings_save_locked(&g_appSettings);
    clear_doc_view_children();
    free(g_uiMonRows); g_uiMonRows = NULL;
    free(g_uiCards);   g_uiCards = NULL;
    free(g_uiPresets); g_uiPresets = NULL;
    free(g_uiScheds);  g_uiScheds = NULL;
    free(g_uiMenuSliders); g_uiMenuSliders = NULL;
    free(g_uiTriggers);    g_uiTriggers = NULL;

    if (g_settingsWnd) {
        vmsg1_id(g_settingsWnd, "setDelegate:", nil);
        vmsg0(g_settingsWnd, "autorelease");
        g_settingsWnd = nil;
    }
    g_tabSegCtrl = nil;
    g_scrollView = nil;
    g_docView = nil;
    g_pendingUiRebuild = false;

    /* Release Dock tile context & drop back to zero-Dock-footprint Accessory policy */
    id app = msg0(C("NSApplication"), "sharedApplication");
    vmsg1_id(app, "setApplicationIconImage:", nil);
    vmsg1_int(app, "setActivationPolicy:", AK_PolicyAccessory);
}

static void imp_window_did_resize(id self, SEL _cmd, id note) {
    (void)self; (void)_cmd; (void)note;
    if (!g_scrollView || !g_docView) return;
    CGRect svB = rmsg0(g_scrollView, "bounds");
    CGRect dvF = rmsg0(g_docView, "frame");
    if (fabs(svB.size.width - dvF.size.width) > 0.5) {
        rebuild_settings_page(false);
    }
}

static void imp_on_wake(id self, SEL _cmd, id note) {
    (void)self; (void)_cmd; (void)note;
    schedule_debounced_refresh(800);
    schedule_rearm_timer();
}

static void imp_app_will_terminate(id self, SEL _cmd, id note) {
    (void)self; (void)_cmd; (void)note;
    CGDisplayRemoveReconfigurationCallback(on_cg_display_reconfig, NULL);
    if (g_schedTimer) {
        dispatch_source_cancel(g_schedTimer);
        dispatch_release(g_schedTimer);
        g_schedTimer = NULL;
    }
    gamma_restore_all();
    sysfilter_restore_if_owned();
    nightshift_restore_if_owned();
    hotkeys_cleanup();
    brightness_cleanup();
}

static id g_appIconImg = nil;
static uint64_t g_dockIconSeq = 0;

static void apply_clear_dock_icon(id app) {
    if (!app) app = msg0(C("NSApplication"), "sharedApplication");
    if (!g_appIconImg) {
        id bundle = msg0(C("NSBundle"), "mainBundle");
        id img = bundle ? msg1_id(bundle, "imageForResource:", ns_str("AppIcon")) : nil;
        if (img) {
            vmsg0(img, "retain");
            g_appIconImg = img;
        }
    }
    if (g_appIconImg) {
        id copy = msg0(g_appIconImg, "copy");
        vmsg1_id(app, "setApplicationIconImage:", copy ? copy : g_appIconImg);
        if (copy) vmsg0(copy, "release");
        id tile = msg0(app, "dockTile");
        if (tile) vmsg0(tile, "display");
    }
}

static void delayed_dock_icon_cb(void *ctx) {
    SeqBox *b = (SeqBox *)ctx;
    uint64_t seq = b ? b->seq : 0;
    free(b);
    if (seq != g_dockIconSeq || !g_settingsWnd) return;
    id app = msg0(C("NSApplication"), "sharedApplication");
    if (imsg0(app, "activationPolicy") == AK_PolicyRegular) {
        apply_clear_dock_icon(app);
    }
}

static void settings_ui_show(void) {
    id app = msg0(C("NSApplication"), "sharedApplication");
    vmsg1_int(app, "setActivationPolicy:", AK_PolicyRegular);

    /* Re-apply live Dock tile image every time Accessory->Regular creates a Dock tile,
       preventing macOS Tahoe from wrapping the static bundle .icns in a gray squircle. */
    apply_clear_dock_icon(app);
    g_dockIconSeq++;
    const int64_t delays_ms[2] = { 60, 250 };
    for (int d = 0; d < 2; d++) {
        SeqBox *b = (SeqBox *)malloc(sizeof(SeqBox));
        if (b) {
            b->seq = g_dockIconSeq;
            dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, delays_ms[d] * NSEC_PER_MSEC),
                             dispatch_get_main_queue(), b, delayed_dock_icon_cb);
        }
    }

    if (g_settingsWnd) {
        vmsg0(g_settingsWnd, "orderFrontRegardless");
        vmsg1_id(g_settingsWnd, "makeKeyAndOrderFront:", nil);
        vmsg1_bool(app, "activateIgnoringOtherApps:", YES);
        return;
    }

    g_uiMonRows = (UiMonRow *)calloc(MAX_KNOWN_MONITORS, sizeof(UiMonRow));
    g_uiCards = (UiRuleCard *)calloc(MAX_SHORTCUT_RULES, sizeof(UiRuleCard));
    g_uiPresets = (UiPresetCard *)calloc(MAX_APP_PRESETS, sizeof(UiPresetCard));
    g_uiScheds = (UiSchedCard *)calloc(MAX_SCHEDULE_RULES, sizeof(UiSchedCard));
    g_uiMenuSliders = (UiSchedCard *)calloc(MAX_MENU_SLIDER_RULES, sizeof(UiSchedCard));
    g_uiTriggers = (UiTriggerRow *)calloc(MAX_PRESET_TRIGGERS, sizeof(UiTriggerRow));

    Class wndCls = objc_getClass("M1DdcSettingsWindow");
    unsigned long mask = AK_WinTitled | AK_WinClosable | AK_WinMiniaturizable | AK_WinResizable;
    g_settingsWnd = ((id (*)(id, SEL, CGRect, unsigned long, unsigned long, BOOL))(void *)objc_msgSend)(
        msg0((id)wndCls, "alloc"), S("initWithContentRect:styleMask:backing:defer:"),
        CGRectMake(0, 0, 760, 620), mask, AK_BackingBuffered, NO);
    vmsg1_bool(g_settingsWnd, "setReleasedWhenClosed:", NO);
    vmsg1_bool(g_settingsWnd, "setRestorable:", NO);
    vmsg1_id(g_settingsWnd, "setTitle:", ns_str(APP_NAME));
    ((void (*)(id, SEL, CGSize))(void *)objc_msgSend)(g_settingsWnd, S("setMinSize:"), CGSizeMake(700, 480));
    vmsg1_id(g_settingsWnd, "setDelegate:", g_uiTarget);
    vmsg0(g_settingsWnd, "center");

    id content = msg0(g_settingsWnd, "contentView");
    CGRect cb = rmsg0(content, "bounds");

    id topBar = msg1_rect(msg0(C("NSView"), "alloc"), "initWithFrame:",
                          CGRectMake(0, cb.size.height - 48.0, cb.size.width, 48.0));
    vmsg1_uint(topBar, "setAutoresizingMask:", AK_ViewWidthSizable | AK_ViewMinYMargin);

    g_tabSegCtrl = msg1_rect(msg0(C("NSSegmentedControl"), "alloc"), "initWithFrame:",
                             CGRectMake((cb.size.width - 660.0) * 0.5, 11.0, 660.0, 26.0));
    vmsg1_int(g_tabSegCtrl, "setSegmentCount:", 5);
    ((void (*)(id, SEL, id, long))(void *)objc_msgSend)(g_tabSegCtrl, S("setLabel:forSegment:"), ns_str("General"), 0L);
    ((void (*)(id, SEL, id, long))(void *)objc_msgSend)(g_tabSegCtrl, S("setLabel:forSegment:"), ns_str("Displays & Hotkeys"), 1L);
    ((void (*)(id, SEL, id, long))(void *)objc_msgSend)(g_tabSegCtrl, S("setLabel:forSegment:"), ns_str("Sliders & Filters"), 2L);
    ((void (*)(id, SEL, id, long))(void *)objc_msgSend)(g_tabSegCtrl, S("setLabel:forSegment:"), ns_str("Presets & Triggers"), 3L);
    ((void (*)(id, SEL, id, long))(void *)objc_msgSend)(g_tabSegCtrl, S("setLabel:forSegment:"), ns_str("Export"), 4L);
    vmsg1_int(g_tabSegCtrl, "setSelectedSegment:", g_activeTab);
    vmsg1_id(g_tabSegCtrl, "setTarget:", g_uiTarget);
    vmsg1_sel(g_tabSegCtrl, "setAction:", S("onTabChanged:"));
    vmsg1_uint(g_tabSegCtrl, "setAutoresizingMask:", AK_ViewMinXMargin | AK_ViewMaxXMargin); /* centered horizontally */
    vmsg1_id(topBar, "addSubview:", g_tabSegCtrl);
    vmsg0(g_tabSegCtrl, "release");

    id sep = msg1_rect(msg0(C("NSBox"), "alloc"), "initWithFrame:", CGRectMake(0, 0, cb.size.width, 1));
    vmsg1_uint(sep, "setBoxType:", 2); /* NSBoxSeparator */
    vmsg1_uint(sep, "setAutoresizingMask:", AK_ViewWidthSizable);
    vmsg1_id(topBar, "addSubview:", sep);
    vmsg0(sep, "release");

    vmsg1_id(content, "addSubview:", topBar);
    vmsg0(topBar, "release");

    g_scrollView = msg1_rect(msg0(C("NSScrollView"), "alloc"), "initWithFrame:",
                             CGRectMake(0, 0, cb.size.width, cb.size.height - 48.0));
    vmsg1_bool(g_scrollView, "setHasVerticalScroller:", YES);
    vmsg1_bool(g_scrollView, "setHasHorizontalScroller:", NO);
    vmsg1_bool(g_scrollView, "setDrawsBackground:", NO);
    vmsg1_uint(g_scrollView, "setBorderType:", AK_NoBorder);
    vmsg1_uint(g_scrollView, "setAutoresizingMask:", AK_ViewWidthSizable | AK_ViewHeightSizable);

    Class flCls = objc_getClass("M1DdcFlippedView");
    g_docView = msg1_rect(msg0((id)flCls, "alloc"), "initWithFrame:", CGRectMake(0, 0, cb.size.width, cb.size.height - 48.0));
    vmsg1_id(g_scrollView, "setDocumentView:", g_docView);
    vmsg0(g_docView, "release");

    vmsg1_id(content, "addSubview:", g_scrollView);
    vmsg0(g_scrollView, "release");

    rebuild_settings_page(true);

    vmsg0(g_settingsWnd, "orderFrontRegardless");
    vmsg1_id(g_settingsWnd, "makeKeyAndOrderFront:", nil);
    vmsg1_bool(app, "activateIgnoringOtherApps:", YES);
}

static CGColorSpaceRef g_pillCs = NULL;
static id g_pillFont2 = nil;
static id g_pillFont3 = nil;
static id g_pillFontTiny = nil;
static id g_pillAttrs2 = nil;
static id g_pillAttrs3 = nil;
static id g_pillAttrsTiny = nil;

typedef struct {
    bool valid;
    int monitor_count;
    int shown;
    bool overflow;
    double status_len;
    int values[MAX_APP_MONITORS];
} PillRenderCache;

static PillRenderCache g_pillCache = {0};
static double g_pillLastStatusLen = -2.0;

static id pill_make_attrs(id font, id color, id pstyle) {
    id d = msg0(msg0(C("NSMutableDictionary"), "alloc"), "init");
    ((void (*)(id, SEL, id, id))(void *)objc_msgSend)(d, S("setObject:forKey:"), font, ns_str("NSFont"));
    ((void (*)(id, SEL, id, id))(void *)objc_msgSend)(d, S("setObject:forKey:"), color, ns_str("NSColor"));
    ((void (*)(id, SEL, id, id))(void *)objc_msgSend)(d, S("setObject:forKey:"), pstyle, ns_str("NSParagraphStyle"));
    return d;
}

static void pill_ensure_styles(void) {
    if (g_pillCs) return;
    g_pillCs = CGColorSpaceCreateDeviceRGB();
    g_pillFont2 = ((id (*)(id, SEL, double, double))(void *)objc_msgSend)(
        C("NSFont"), S("monospacedDigitSystemFontOfSize:weight:"), 9.5, AK_FONT_SEMIBOLD);
    vmsg0(g_pillFont2, "retain");
    g_pillFont3 = ((id (*)(id, SEL, double, double))(void *)objc_msgSend)(
        C("NSFont"), S("monospacedDigitSystemFontOfSize:weight:"), 7.4, AK_FONT_BOLD);
    vmsg0(g_pillFont3, "retain");
    g_pillFontTiny = ((id (*)(id, SEL, double, double))(void *)objc_msgSend)(
        C("NSFont"), S("monospacedDigitSystemFontOfSize:weight:"), 6.4, AK_FONT_BOLD);
    vmsg0(g_pillFontTiny, "retain");

    id pstyle = msg0(msg0(C("NSMutableParagraphStyle"), "alloc"), "init");
    vmsg1_int(pstyle, "setAlignment:", AK_AlignCenter);
    id blk = msg0(C("NSColor"), "blackColor");
    g_pillAttrs2 = pill_make_attrs(g_pillFont2, blk, pstyle);
    g_pillAttrs3 = pill_make_attrs(g_pillFont3, blk, pstyle);
    g_pillAttrsTiny = pill_make_attrs(g_pillFontTiny, blk, pstyle);
    vmsg0(pstyle, "release");
}

static int pill_get_max_slots(void) {
    double screenW = 1440.0;
    id scr = msg0(C("NSScreen"), "mainScreen");
    if (!scr) {
        id screens = msg0(C("NSScreen"), "screens");
        if (screens && imsg0(screens, "count") > 0) {
            scr = ((id (*)(id, SEL, unsigned long))(void *)objc_msgSend)(screens, S("objectAtIndex:"), 0UL);
        }
    }
    if (scr) {
        CGRect f = rmsg0(scr, "frame");
        if (f.size.width > 0.0) screenW = f.size.width;
    }
    /* Guarantee >= 10 slots while preventing massive arrays (>18..32) from hitting notched menu bars */
    int slots = (int)((screenW * 0.25) / 20.0);
    if (slots < 10) slots = 10;
    if (slots > MAX_APP_MONITORS) slots = MAX_APP_MONITORS;
    return slots;
}

static id create_pill_tray_icon(const PillLayout *L, const int *vals) {
    id pool = pool_push();
    pill_ensure_styles();

    const double scale = 2.0;
    int pxW = (int)(L->img_w * scale + 0.5);
    int pxH = (int)(L->img_h * scale + 0.5);
    CGContextRef ctx = CGBitmapContextCreate(NULL, (size_t)pxW, (size_t)pxH, 8, (size_t)(pxW * 4),
                                             g_pillCs, kCGImageAlphaPremultipliedLast);
    if (!ctx) {
        pool_pop(pool);
        return nil;
    }

    CGContextScaleCTM(ctx, scale, scale);
    id gctx = ((id (*)(id, SEL, CGContextRef, BOOL))(void *)objc_msgSend)(
        C("NSGraphicsContext"), S("graphicsContextWithCGContext:flipped:"), ctx, NO);
    if (gctx) {
        vmsg0(C("NSGraphicsContext"), "saveGraphicsState");
        vmsg1_id(C("NSGraphicsContext"), "setCurrentContext:", gctx);

        id blk = msg0(C("NSColor"), "blackColor");
        vmsg0(blk, "setStroke");
        vmsg0(blk, "setFill");

        id path = ((id (*)(id, SEL, CGRect, double, double))(void *)objc_msgSend)(
            C("NSBezierPath"), S("bezierPathWithRoundedRect:xRadius:yRadius:"),
            CGRectMake(0.75, 0.75, L->pill_w, L->pill_h), 4.5, 4.5);
        vmsg1_dbl(path, "setLineWidth:", 1.25);
        vmsg0(path, "stroke");

        if (L->is_empty) {
            /* Zero monitors: draw a compact sun inside the 18.5x18.5 square pill */
            double cx = L->img_w * 0.5, cy = L->img_h * 0.5, r = 2.8;
            CGContextSetRGBStrokeColor(ctx, 0.0, 0.0, 0.0, 1.0);
            CGContextSetLineWidth(ctx, 1.15);
            CGContextSetLineCap(ctx, kCGLineCapRound);
            CGContextStrokeEllipseInRect(ctx, CGRectMake(cx - r, cy - r, r * 2.0, r * 2.0));
            for (int k = 0; k < 8; k++) {
                double a = (double)k * (M_PI / 4.0);
                CGContextMoveToPoint(ctx, cx + cos(a) * 4.4, cy + sin(a) * 4.4);
                CGContextAddLineToPoint(ctx, cx + cos(a) * 6.0, cy + sin(a) * 6.0);
                CGContextStrokePath(ctx);
            }
        } else {
            CGContextSaveGState(ctx);
            CGContextSetRGBStrokeColor(ctx, 0.0, 0.0, 0.0, 0.5);
            CGContextSetLineWidth(ctx, 1.0);
            for (int i = 1; i < L->shown; i++) {
                double sx = 0.75 + (double)i * L->cell_w;
                CGContextMoveToPoint(ctx, sx, 1.35);
                CGContextAddLineToPoint(ctx, sx, 18.65);
                CGContextStrokePath(ctx);
            }
            CGContextRestoreGState(ctx);

            for (int i = 0; i < L->shown; i++) {
                char buf[16];
                if (L->overflow && i == L->shown - 1) {
                    if (L->overflow_rem > 99) copy_str(buf, sizeof(buf), "99+");
                    else snprintf(buf, sizeof(buf), "+%d", L->overflow_rem);
                } else {
                    int v = vals[i];
                    if (v < 0) v = 0;
                    if (v > 100) v = 100;
                    snprintf(buf, sizeof(buf), "%d", v);
                }

                id nsTxt = ns_str(buf);
                bool three_char = (strlen(buf) >= 3);
                id attrs = three_char ? g_pillAttrs3 : g_pillAttrs2;
                CGSize sz = szmsg1_id(nsTxt, "sizeWithAttributes:", attrs);
                if (sz.width > L->cell_w - 2.0) {
                    attrs = g_pillAttrsTiny;
                    sz = szmsg1_id(nsTxt, "sizeWithAttributes:", attrs);
                }
                id curCtx = msg0(C("NSGraphicsContext"), "currentContext");
                CGContextRef cg = curCtx ? ((CGContextRef (*)(id, SEL))(void *)objc_msgSend)(curCtx, S("CGContext")) : NULL;
                CFAttributedStringRef as = CFAttributedStringCreate(kCFAllocatorDefault, (CFStringRef)nsTxt, (CFDictionaryRef)attrs);
                CTLineRef line = as ? CTLineCreateWithAttributedString(as) : NULL;
                if (as) CFRelease(as);
                double cellX = 0.75 + (double)i * L->cell_w;
                if (cg && line) {
                    CGRect gb = CTLineGetBoundsWithOptions(line, kCTLineBoundsUseGlyphPathBounds);
                    if (CGRectIsNull(gb) || CGRectIsEmpty(gb)) {
                        double fx = cellX + (L->cell_w - sz.width) * 0.5;
                        double fy = 0.75 + (L->pill_h - sz.height) * 0.5;
                        ((void (*)(id, SEL, CGRect, id))(void *)objc_msgSend)(
                            nsTxt, S("drawInRect:withAttributes:"),
                            CGRectMake(fx, fy, sz.width, sz.height), attrs);
                    } else {
                        /* Center actual vector glyph ink inside the pill/square with a subtle optical bias */
                        double pillMidY = 0.75 + L->pill_h * 0.5 + 0.08;
                        double tx = cellX + (L->cell_w - gb.size.width) * 0.5 - gb.origin.x;
                        double tyBase = pillMidY - (gb.origin.y + gb.size.height * 0.5);
                        CGContextSetTextMatrix(cg, CGAffineTransformIdentity);
                        CGContextSetTextPosition(cg, tx, tyBase);
                        CTLineDraw(line, cg);
                    }
                }
                if (line) CFRelease(line);
            }
        }

        vmsg0(C("NSGraphicsContext"), "restoreGraphicsState");
    }

    CGImageRef cgImg = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    id img = nil;
    if (cgImg) {
        img = ((id (*)(id, SEL, CGImageRef, CGSize))(void *)objc_msgSend)(
            msg0(C("NSImage"), "alloc"), S("initWithCGImage:size:"),
            cgImg, CGSizeMake(L->img_w, L->img_h));
        CGImageRelease(cgImg);
        if (img) vmsg1_bool(img, "setTemplate:", YES);
    }
    pool_pop(pool);
    return img; /* +1 retained or nil */
}

static void update_tray_pill_icon(bool force_tooltip) {
    if (!g_statusItem) return;
    id btn = msg0(g_statusItem, "button");
    if (!btn) return;

    KnownMonitorView known[MAX_KNOWN_MONITORS];
    int n = brightness_get_known_monitors(known, MAX_KNOWN_MONITORS);
    int vals[MAX_APP_MONITORS];
    int connIdx[MAX_APP_MONITORS];
    int connCount = 0;
    for (int i = 0; i < n && connCount < MAX_APP_MONITORS; i++) {
        if (!known[i].is_connected) continue;
        int b = known[i].current_brightness;
        if (b < 0) b = 0;
        if (b > 100) b = 100;
        vals[connCount] = b;
        connIdx[connCount] = i;
        connCount++;
    }

    int maxSlots = pill_get_max_slots();
    PillLayout L = pill_compute_layout(connCount, maxSlots);

    int cmpN = L.is_empty ? 0 : (L.overflow ? (L.shown - 1) : L.shown);
    bool imageChanged = (!g_pillCache.valid ||
                         g_pillCache.monitor_count != connCount ||
                         g_pillCache.shown != L.shown ||
                         g_pillCache.overflow != L.overflow ||
                         fabs(g_pillCache.status_len - L.status_len) > 0.01);
    if (!imageChanged) {
        for (int i = 0; i < cmpN; i++) {
            if (g_pillCache.values[i] != vals[i]) {
                imageChanged = true;
                break;
            }
        }
    }

    if (imageChanged) {
        if (fabs(L.status_len - g_pillLastStatusLen) > 0.01) {
            vmsg1_dbl(g_statusItem, "setLength:", L.status_len);
            g_pillLastStatusLen = L.status_len;
        }
        id icon = create_pill_tray_icon(&L, vals);
        if (icon) {
            vmsg1_id(btn, "setTitle:", ns_str(""));
            vmsg1_id(btn, "setImage:", icon);
            vmsg0(icon, "release");
        } else {
            char fb[16];
            if (connCount <= 0) copy_str(fb, sizeof(fb), "☀");
            else snprintf(fb, sizeof(fb), "%d", vals[0]);
            vmsg1_id(btn, "setImage:", nil);
            vmsg1_id(btn, "setTitle:", ns_str(fb));
        }

        g_pillCache.valid = true;
        g_pillCache.monitor_count = connCount;
        g_pillCache.shown = L.shown;
        g_pillCache.overflow = L.overflow;
        g_pillCache.status_len = L.status_len;
        for (int i = 0; i < cmpN; i++) g_pillCache.values[i] = vals[i];
    }

    if (imageChanged || force_tooltip) {
        if (connCount == 0) {
            vmsg1_id(btn, "setToolTip:", ns_str("m1ddc Wrapper — No displays detected"));
        } else {
            char tip[2048];
            size_t pos = 0;
            tip[0] = '\0';
            for (int i = 0; i < connCount && pos + 8 < sizeof(tip); i++) {
                const KnownMonitorView *kv = &known[connIdx[i]];
                int wrote = snprintf(tip + pos, sizeof(tip) - pos, "%s%s: %d",
                                     (i > 0) ? "\n" : "",
                                     kv->display_name[0] ? kv->display_name : "Display",
                                     vals[i]);
                if (wrote < 0) break;
                if ((size_t)wrote >= sizeof(tip) - pos) {
                    pos = sizeof(tip) - 1;
                    break;
                }
                pos += (size_t)wrote;
            }
            vmsg1_id(btn, "setToolTip:", ns_str(tip));
        }
    }
}

static void setup_app_menus(id app) {
    id mainMenu = msg0(msg0(C("NSMenu"), "alloc"), "init");
    id appItem = msg0(msg0(C("NSMenuItem"), "alloc"), "init");
    id appSub = msg0(msg0(C("NSMenu"), "alloc"), "init");
    id closeIt = ((id (*)(id, SEL, id, SEL, id))(void *)objc_msgSend)(
        msg0(C("NSMenuItem"), "alloc"), S("initWithTitle:action:keyEquivalent:"),
        ns_str("Close Window"), S("performClose:"), ns_str("w"));
    id quitIt = ((id (*)(id, SEL, id, SEL, id))(void *)objc_msgSend)(
        msg0(C("NSMenuItem"), "alloc"), S("initWithTitle:action:keyEquivalent:"),
        ns_str("Quit m1ddc Wrapper"), S("terminate:"), ns_str("q"));
    vmsg1_id(appSub, "addItem:", closeIt);
    vmsg1_id(appSub, "addItem:", quitIt);
    vmsg1_id(appItem, "setSubmenu:", appSub);
    vmsg1_id(mainMenu, "addItem:", appItem);

    /* Edit menu enables Cmd+C / Cmd+V / Cmd+X / Cmd+A inside Nickname fields */
    id editItem = msg0(msg0(C("NSMenuItem"), "alloc"), "init");
    id editSub = msg1_id(msg0(C("NSMenu"), "alloc"), "initWithTitle:", ns_str("Edit"));
    static const struct { const char *t; const char *s; const char *k; } editCmds[] = {
        { "Undo", "undo:", "z" },
        { "Cut", "cut:", "x" },
        { "Copy", "copy:", "c" },
        { "Paste", "paste:", "v" },
        { "Select All", "selectAll:", "a" }
    };
    for (size_t i = 0; i < sizeof(editCmds) / sizeof(editCmds[0]); i++) {
        id mi = ((id (*)(id, SEL, id, SEL, id))(void *)objc_msgSend)(
            msg0(C("NSMenuItem"), "alloc"), S("initWithTitle:action:keyEquivalent:"),
            ns_str(editCmds[i].t), S(editCmds[i].s), ns_str(editCmds[i].k));
        vmsg1_id(editSub, "addItem:", mi);
        vmsg0(mi, "release");
    }
    vmsg1_id(editItem, "setSubmenu:", editSub);
    vmsg1_id(mainMenu, "addItem:", editItem);
    vmsg1_id(app, "setMainMenu:", mainMenu);

    vmsg0(closeIt, "release"); vmsg0(quitIt, "release");
    vmsg0(appSub, "release"); vmsg0(appItem, "release");
    vmsg0(editSub, "release"); vmsg0(editItem, "release");
    vmsg0(mainMenu, "release");
}

static void register_objc_classes(void) {
    Class flCls = objc_allocateClassPair((Class)C("NSView"), "M1DdcFlippedView", 0);
    class_addMethod(flCls, S("isFlipped"), (IMP)flipped_yes_imp, "c@:");
    objc_registerClassPair(flCls);

    Class pvCls = objc_allocateClassPair((Class)C("NSView"), "M1DdcGammaPreviewView", 0);
    class_addMethod(pvCls, S("drawRect:"), (IMP)gamma_preview_draw_imp, "v@:{CGRect={CGPoint=dd}{CGSize=dd}}");
    objc_registerClassPair(pvCls);

    Class hkCls = objc_allocateClassPair((Class)C("NSView"), "M1DdcHotkeyView", 0);
    class_addIvar(hkCls, "hkState", sizeof(void *), 3, "^v");
    class_addMethod(hkCls, S("acceptsFirstResponder"), (IMP)hkbox_accepts_first_imp, "c@:");
    class_addMethod(hkCls, S("becomeFirstResponder"), (IMP)hkbox_become_first_imp, "c@:");
    class_addMethod(hkCls, S("resignFirstResponder"), (IMP)hkbox_resign_first_imp, "c@:");
    class_addMethod(hkCls, S("mouseDown:"), (IMP)hkbox_mousedown_imp, "v@:@");
    class_addMethod(hkCls, S("drawRect:"), (IMP)hkbox_draw_imp, "v@:{CGRect={CGPoint=dd}{CGSize=dd}}");
    class_addMethod(hkCls, S("dealloc"), (IMP)hkbox_dealloc_imp, "v@:");
    objc_registerClassPair(hkCls);
    Ivar iv = class_getInstanceVariable(hkCls, "hkState");
    if (iv) g_hkBoxIvarOffset = ivar_getOffset(iv);

    Class wndCls = objc_allocateClassPair((Class)C("NSWindow"), "M1DdcSettingsWindow", 0);
    class_addMethod(wndCls, S("sendEvent:"), (IMP)settings_wnd_send_event_imp, "v@:@");
    class_addMethod(wndCls, S("performKeyEquivalent:"), (IMP)settings_wnd_key_equiv_imp, "c@:@");
    objc_registerClassPair(wndCls);

    Class delCls = objc_allocateClassPair((Class)C("NSObject"), "M1DdcDelegate", 0);
    class_addMethod(delCls, S("menuNeedsUpdate:"), (IMP)imp_menu_needs_update, "v@:@");
    class_addMethod(delCls, S("menuDidClose:"), (IMP)imp_menu_did_close, "v@:@");
    class_addMethod(delCls, S("onMenuSliderChanged:"), (IMP)imp_on_menu_slider, "v@:@");
    class_addMethod(delCls, S("onMonitorSliderChanged:"), (IMP)imp_on_mon_slider, "v@:@");
    class_addMethod(delCls, S("onRefreshClicked:"), (IMP)imp_on_refresh, "v@:@");
    class_addMethod(delCls, S("onOpenSettingsClicked:"), (IMP)imp_on_open_settings, "v@:@");
    class_addMethod(delCls, S("onStatusItemClicked:"), (IMP)imp_on_status_item_clicked, "v@:@");
    class_addMethod(delCls, S("onClickActionChanged:"), (IMP)imp_on_click_action_changed, "v@:@");
    class_addMethod(delCls, S("onClickGammaChanged:"), (IMP)imp_on_click_gamma_changed, "v@:@");
    class_addMethod(delCls, S("onClickPresetChanged:"), (IMP)imp_on_click_preset_changed, "v@:@");
    class_addMethod(delCls, S("onDefaultBriSlidersChanged:"), (IMP)imp_on_default_bri_sliders, "v@:@");
    class_addMethod(delCls, S("onAddMenuSliderClicked:"), (IMP)imp_on_add_menu_slider, "v@:@");
    class_addMethod(delCls, S("onMenuSliderTargetChanged:"), (IMP)imp_on_msl_target, "v@:@");
    class_addMethod(delCls, S("onMenuSliderFeatureChanged:"), (IMP)imp_on_msl_feature, "v@:@");
    class_addMethod(delCls, S("onDeleteMenuSlider:"), (IMP)imp_on_msl_delete, "v@:@");
    class_addMethod(delCls, S("onAddCustomGammaClicked:"), (IMP)imp_on_add_custom_gamma, "v@:@");
    class_addMethod(delCls, S("onCustomGammaInvert:"), (IMP)imp_on_cg_invert, "v@:@");
    class_addMethod(delCls, S("onCustomGammaEdit:"), (IMP)imp_on_cg_edit_toggle, "v@:@");
    class_addMethod(delCls, S("onCustomGammaSlider:"), (IMP)imp_on_cg_rgb_slider, "v@:@");
    class_addMethod(delCls, S("onDeleteCustomGamma:"), (IMP)imp_on_cg_delete, "v@:@");
    class_addMethod(delCls, S("onTabChanged:"), (IMP)imp_on_tab_changed, "v@:@");
    class_addMethod(delCls, S("onRemoveOfflineMonitor:"), (IMP)imp_on_remove_offline, "v@:@");
    class_addMethod(delCls, S("onAddHotkeyClicked:"), (IMP)imp_on_add_hotkey, "v@:@");
    class_addMethod(delCls, S("onClearHotkey:"), (IMP)imp_on_clear_hk, "v@:@");
    class_addMethod(delCls, S("onDeleteHotkey:"), (IMP)imp_on_delete_hk, "v@:@");
    class_addMethod(delCls, S("onToggleRuleEnabled:"), (IMP)imp_on_toggle_rule, "v@:@");
    class_addMethod(delCls, S("onRuleFeatureChanged:"), (IMP)imp_on_rule_feature, "v@:@");
    class_addMethod(delCls, S("onRuleTargetChanged:"), (IMP)imp_on_rule_target, "v@:@");
    class_addMethod(delCls, S("onRuleActionChanged:"), (IMP)imp_on_rule_action, "v@:@");
    class_addMethod(delCls, S("onRuleStepperChanged:"), (IMP)imp_on_rule_stepper, "v@:@");
    class_addMethod(delCls, S("onRuleUnitChanged:"), (IMP)imp_on_rule_unit, "v@:@");
    class_addMethod(delCls, S("onRulePowerChanged:"), (IMP)imp_on_rule_power, "v@:@");
    class_addMethod(delCls, S("onRuleMuteChanged:"), (IMP)imp_on_rule_mute, "v@:@");
    class_addMethod(delCls, S("onRuleInputPreset:"), (IMP)imp_on_rule_input_preset, "v@:@");
    class_addMethod(delCls, S("controlTextDidChange:"), (IMP)imp_text_did_change, "v@:@");
    class_addMethod(delCls, S("controlTextDidEndEditing:"), (IMP)imp_text_did_end, "v@:@");
    class_addMethod(delCls, S("onLoginChkChanged:"), (IMP)imp_on_login_chk, "v@:@");
    class_addMethod(delCls, S("onDdcWaitStepper:"), (IMP)imp_on_ddc_wait_stepper, "v@:@");
    class_addMethod(delCls, S("onExportClicked:"), (IMP)imp_on_export, "v@:@");
    class_addMethod(delCls, S("onImportClicked:"), (IMP)imp_on_import, "v@:@");
    class_addMethod(delCls, S("onResetClicked:"), (IMP)imp_on_reset, "v@:@");
    class_addMethod(delCls, S("onOpenFolderClicked:"), (IMP)imp_on_open_folder, "v@:@");
    class_addMethod(delCls, S("windowWillClose:"), (IMP)imp_window_will_close, "v@:@");
    class_addMethod(delCls, S("windowDidResize:"), (IMP)imp_window_did_resize, "v@:@");
    class_addMethod(delCls, S("onSystemWake:"), (IMP)imp_on_wake, "v@:@");
    class_addMethod(delCls, S("onAppActivated:"), (IMP)imp_on_app_activated, "v@:@");
    class_addMethod(delCls, S("onMenuFilterSelected:"), (IMP)imp_on_menu_filter_selected, "v@:@");
    class_addMethod(delCls, S("onMenuGrayscaleToggle:"), (IMP)imp_on_menu_grayscale_toggle, "v@:@");
    class_addMethod(delCls, S("onMonitorFilterChanged:"), (IMP)imp_on_mon_filter_changed, "v@:@");
    class_addMethod(delCls, S("onSysFilterOptInChanged:"), (IMP)imp_on_sys_filter_optin, "v@:@");
    class_addMethod(delCls, S("onAddPresetClicked:"), (IMP)imp_on_add_preset, "v@:@");
    class_addMethod(delCls, S("onPresetBrowse:"), (IMP)imp_on_preset_browse, "v@:@");
    class_addMethod(delCls, S("onPresetRunning:"), (IMP)imp_on_preset_running, "v@:@");
    class_addMethod(delCls, S("onPresetEnable:"), (IMP)imp_on_preset_enable, "v@:@");
    class_addMethod(delCls, S("onPresetTarget:"), (IMP)imp_on_preset_target, "v@:@");
    class_addMethod(delCls, S("onPresetGamma:"), (IMP)imp_on_preset_gamma, "v@:@");
    class_addMethod(delCls, S("onPresetNightShift:"), (IMP)imp_on_preset_ns, "v@:@");
    class_addMethod(delCls, S("onPresetDelete:"), (IMP)imp_on_preset_delete, "v@:@");
    class_addMethod(delCls, S("onAddScheduleClicked:"), (IMP)imp_on_add_schedule, "v@:@");
    class_addMethod(delCls, S("onSchedEnable:"), (IMP)imp_on_sched_enable, "v@:@");
    class_addMethod(delCls, S("onSchedTarget:"), (IMP)imp_on_sched_target, "v@:@");
    class_addMethod(delCls, S("onSchedGamma:"), (IMP)imp_on_sched_gamma, "v@:@");
    class_addMethod(delCls, S("onSchedPreset:"), (IMP)imp_on_sched_preset, "v@:@");
    class_addMethod(delCls, S("onAddTriggerClicked:"), (IMP)imp_on_add_trigger, "v@:@");
    class_addMethod(delCls, S("onTriggerPreset:"), (IMP)imp_on_trigger_preset, "v@:@");
    class_addMethod(delCls, S("onTriggerType:"), (IMP)imp_on_trigger_type, "v@:@");
    class_addMethod(delCls, S("onTriggerBrowse:"), (IMP)imp_on_trigger_browse, "v@:@");
    class_addMethod(delCls, S("onTriggerRunning:"), (IMP)imp_on_trigger_running, "v@:@");
    class_addMethod(delCls, S("onTriggerEnable:"), (IMP)imp_on_trigger_enable, "v@:@");
    class_addMethod(delCls, S("onTriggerDelete:"), (IMP)imp_on_trigger_delete, "v@:@");
    class_addMethod(delCls, S("onSchedDelete:"), (IMP)imp_on_sched_delete, "v@:@");
    class_addMethod(delCls, S("applicationWillTerminate:"), (IMP)imp_app_will_terminate, "v@:@");
    objc_registerClassPair(delCls);
}

/* Single-instance lock & CFMessagePort IPC */
static int g_lockFd = -1;
static CFMessagePortRef g_ipcPort = NULL;

static CFDataRef on_ipc_message(CFMessagePortRef local, SInt32 msgid, CFDataRef data, void *info) {
    (void)local; (void)msgid; (void)data; (void)info;
    settings_ui_show();
    return NULL;
}

static bool acquire_single_instance(bool show_existing_if_locked) {
    char lockPath[1024];
    snprintf(lockPath, sizeof(lockPath), "%s/app.lock", get_app_support_dir());
    g_lockFd = open(lockPath, O_CREAT | O_RDWR, 0644);
    if (g_lockFd < 0) return true;

    if (flock(g_lockFd, LOCK_EX | LOCK_NB) != 0) {
        close(g_lockFd);
        g_lockFd = -1;
        if (show_existing_if_locked) {
            CFMessagePortRef remote = CFMessagePortCreateRemote(kCFAllocatorDefault, CFSTR(IPC_PORT_NAME));
            if (remote) {
                CFMessagePortSendRequest(remote, 1, NULL, 1.0, 0.0, NULL, NULL);
                CFMessagePortInvalidate(remote);
                CFRelease(remote);
            }
        }
        return false;
    }

    Boolean shouldFree = false;
    g_ipcPort = CFMessagePortCreateLocal(kCFAllocatorDefault, CFSTR(IPC_PORT_NAME),
                                         on_ipc_message, NULL, &shouldFree);
    if (g_ipcPort) {
        CFRunLoopSourceRef src = CFMessagePortCreateRunLoopSource(kCFAllocatorDefault, g_ipcPort, 0);
        if (src) {
            CFRunLoopAddSource(CFRunLoopGetMain(), src, kCFRunLoopCommonModes);
            CFRelease(src);
        }
    }
    return true;
}

int main(int argc, char **argv) {
    bool is_silent = false;
    int cli_read_wait = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--silent") == 0 || strcmp(argv[i], "--background") == 0) {
            is_silent = true;
        } else if (strcmp(argv[i], "--settings") == 0) {
            is_silent = false;
        } else if (strcmp(argv[i], "--read-wait") == 0 && i + 1 < argc) {
            cli_read_wait = atoi(argv[++i]);
        }
    }

    if (!acquire_single_instance(!is_silent)) {
        return 0;
    }

    id pool = pool_push();
    register_objc_classes();

    settings_load(&g_appSettings);
    if (cli_read_wait >= 1 && cli_read_wait <= DDC_READ_WAIT_MAX_MS) {
        g_appSettings.ddc_read_wait_ms = cli_read_wait;
    }

    id app = msg0(C("NSApplication"), "sharedApplication");
    vmsg1_int(app, "setActivationPolicy:", is_silent ? AK_PolicyAccessory : AK_PolicyRegular);

    g_uiTarget = msg0(msg0(C("M1DdcDelegate"), "alloc"), "init");
    vmsg1_id(app, "setDelegate:", g_uiTarget);
    setup_app_menus(app);

    brightness_init(&g_appSettings);
    sync_builtin_brightness_notifications();
    hotkeys_init(&g_appSettings);

    /* Menu bar status item */
    id bar = msg0(C("NSStatusBar"), "systemStatusBar");
    g_statusItem = ((id (*)(id, SEL, double))(void *)objc_msgSend)(bar, S("statusItemWithLength:"), -2.0);
    vmsg0(g_statusItem, "retain");
    g_pillLastStatusLen = -2.0;
    id btn = msg0(g_statusItem, "button");
    if (btn) {
        vmsg1_uint(btn, "setImagePosition:", (unsigned long)AK_ImageOnly);
        vmsg1_uint(btn, "setImageScaling:", (unsigned long)AK_ImageScaleNone);
        vmsg1_id(btn, "setTarget:", g_uiTarget);
        vmsg1_sel(btn, "setAction:", S("onStatusItemClicked:"));
        /* NSEventMaskLeftMouseUp (1<<2) | NSEventMaskRightMouseUp (1<<4) = 0x14 */
        vmsg1_uint(btn, "sendActionOn:", 0x14UL);
    }
    update_tray_pill_icon(true);

    g_statusMenu = msg0(msg0(C("NSMenu"), "alloc"), "init");
    vmsg1_id(g_statusMenu, "setDelegate:", g_uiTarget);

    /* Hotplug & wake listeners */
    CGDisplayRegisterReconfigurationCallback(on_cg_display_reconfig, NULL);
    id wsnc = msg0(msg0(C("NSWorkspace"), "sharedWorkspace"), "notificationCenter");
    ((void (*)(id, SEL, id, SEL, id, id))(void *)objc_msgSend)(
        wsnc, S("addObserver:selector:name:object:"),
        g_uiTarget, S("onSystemWake:"), ns_str("NSWorkspaceDidWakeNotification"), nil);
    ((void (*)(id, SEL, id, SEL, id, id))(void *)objc_msgSend)(
        wsnc, S("addObserver:selector:name:object:"),
        g_uiTarget, S("onSystemWake:"), ns_str("NSWorkspaceScreensDidWakeNotification"), nil);
    ((void (*)(id, SEL, id, SEL, id, id))(void *)objc_msgSend)(
        wsnc, S("addObserver:selector:name:object:"),
        g_uiTarget, S("onAppActivated:"), ns_str("NSWorkspaceDidActivateApplicationNotification"), nil);
    id dnc = msg0(C("NSDistributedNotificationCenter"), "defaultCenter");
    if (dnc) {
        ((void (*)(id, SEL, id, SEL, id, id))(void *)objc_msgSend)(
            dnc, S("addObserver:selector:name:object:"),
            g_uiTarget, S("onSystemWake:"), ns_str("com.apple.screenIsUnlocked"), nil);
    }
    schedule_rearm_timer();

    if (!is_silent) {
        settings_ui_show();
    }

    pool_pop(pool);
    vmsg0(app, "run");
    return 0;
}

#else /* M1DDC_GUI_TEST */

/* ============================================================================
 * SECTION 8: Unit & Concurrency Test Suite (-DM1DDC_GUI_TEST)
 * ============================================================================ */

static void dispatch_ui_sync(const char *hw_id, int brightness, bool full_refresh) {
    (void)hw_id; (void)brightness; (void)full_refresh;
}

#define ASSERT_TRUE(x) do { if (!(x)) { printf("[FAIL] Line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define ASSERT_STR_EQ(a, b) do { if (strcmp((a), (b)) != 0) { printf("[FAIL] Line %d: expected '%s', got '%s'\n", __LINE__, (b), (a)); return 1; } } while (0)

static int test_ddc_scaling_and_math(void) {
    printf("[TEST] DDC scaling & math...\n");
    ASSERT_TRUE(ddc_scale_from_raw(0, 255) == 0);
    ASSERT_TRUE(ddc_scale_from_raw(255, 255) == 100);
    ASSERT_TRUE(ddc_scale_from_raw(32, 64) == 50);
    ASSERT_TRUE(ddc_scale_from_raw(10, 0) == 50);
    ASSERT_TRUE(ddc_scale_from_raw(120, 100) == 100);
    ASSERT_TRUE(ddc_scale_to_raw(0, 255) == 0);
    ASSERT_TRUE(ddc_scale_to_raw(100, 255) == 255);
    ASSERT_TRUE(ddc_scale_to_raw(50, 255) == 128);
    ASSERT_TRUE(ddc_scale_to_raw(-5, 100) == 0);
    ASSERT_TRUE(ddc_scale_to_raw(150, 100) == 100);

    ASSERT_TRUE(ddc_compute_next_value(95, SHORTCUT_INCREASE, 10, 0, 100) == 100);
    ASSERT_TRUE(ddc_compute_next_value(5, SHORTCUT_DECREASE, 10, 0, 100) == 0);
    ASSERT_TRUE(ddc_compute_next_value(80, SHORTCUT_SET_TO, 0, 0, 100) == 0);
    ASSERT_TRUE(ddc_compute_next_value(1, SHORTCUT_SET_TO, 99, 1, 5) == 5);
    printf("  -> PASS\n");
    return 0;
}

static int test_json_and_unicode_escapes(void) {
    printf("[TEST] JSON DOM roundtrip & \\u002B escape decoding...\n");
    const char *sample =
        "{\n"
        "  \"UsePointsForBrightness\": true,\n"
        "  \"DdcReadWaitMs\": 80,\n"
        "  \"BrightnessShortcuts\": [\n"
        "    {\"Id\":\"r1\",\"Accelerator\":\"Ctrl\\u002BOpt\\u002BDown\",\"TargetMonitorId\":\"EXT_10AC_A0EC_SN_4K8X\",\"Feature\":\"Brightness\",\"Action\":\"Decrease\",\"Value\":10,\"Unit\":\"pts\",\"Enabled\":true},\n"
        "    {\"Id\":\"r2\",\"Accelerator\":\"Cmd+Shift+0\",\"TargetMonitorId\":\"EXT_10AC_A0EC_SN_4K8X\",\"Feature\":\"Brightness\",\"Action\":\"SetTo\",\"Value\":0,\"Unit\":\"%\",\"Enabled\":true}\n"
        "  ],\n"
        "  \"KnownMonitors\": [\n"
        "    {\"HardwareId\":\"EXT_10AC_A0EC_SN_4K8X\",\"SystemModelName\":\"DELL U2718Q\",\"Nickname\":\"Main 4K\",\"IsInternal\":false}\n"
        "  ]\n"
        "}";
    JsonValue *root = json_parse(sample);
    ASSERT_TRUE(root != NULL);

    AppSettings s;
    ASSERT_TRUE(settings_parse_json(root, &s, true));
    json_free(root);
    ASSERT_TRUE(s.ddc_read_wait_ms == 80);
    ASSERT_TRUE(s.shortcut_count == 2);
    ASSERT_STR_EQ(s.shortcuts[0].accelerator, "Ctrl+Opt+Down");
    ASSERT_TRUE(s.shortcuts[1].action == SHORTCUT_SET_TO && s.shortcuts[1].value == 0);
    ASSERT_TRUE(s.known_monitor_count == 1);
    ASSERT_STR_EQ(s.known_monitors[0].nickname, "Main 4K");

    ASSERT_TRUE(settings_save(&s));
    AppSettings loaded;
    ASSERT_TRUE(settings_load(&loaded));
    ASSERT_TRUE(loaded.shortcut_count == 2);
    ASSERT_TRUE(loaded.shortcuts[1].value == 0);
    ASSERT_STR_EQ(loaded.known_monitors[0].nickname, "Main 4K");

    /* Corrupt JSON fallback */
    char path[1024];
    settings_get_path(path, sizeof(path));
    FILE *f = fopen(path, "wb");
    ASSERT_TRUE(f != NULL);
    fputs("<<corrupt_data\x01\x02>>", f);
    fclose(f);
    ASSERT_TRUE(!settings_load(&loaded));
    ASSERT_TRUE(loaded.ddc_read_wait_ms == 50);
    ASSERT_TRUE(loaded.shortcut_count == 0);
    printf("  -> PASS\n");
    return 0;
}

static int test_tandem_unplug_persistence_and_id_upgrade(void) {
    printf("[TEST] Tandem monitor unplug persistence & canonical ID upgrade...\n");
    AppSettings s;
    settings_get_default(&s);

    /* Monitor A initially known by legacy CG UUID, Monitor B known by SN */
    s.known_monitor_count = 2;
    copy_str(s.known_monitors[0].hardware_id, 128, "EXT_UUID_AAAA-1111");
    copy_str(s.known_monitors[0].cg_uuid, 64, "AAAA-1111");
    copy_str(s.known_monitors[0].system_model_name, 128, "LG 27UK");
    copy_str(s.known_monitors[0].nickname, 64, "LeftMonitor");

    copy_str(s.known_monitors[1].hardware_id, 128, "EXT_10AC_A0EC_SN_9999");
    copy_str(s.known_monitors[1].alph_num_serial, 64, "9999");
    copy_str(s.known_monitors[1].system_model_name, 128, "DELL U2718Q");
    copy_str(s.known_monitors[1].nickname, 64, "RightMonitor");

    /* Two shortcuts mapped to Monitor A, two to Monitor B */
    s.shortcut_count = 4;
    copy_str(s.shortcuts[0].id, 64, "s0");
    copy_str(s.shortcuts[0].accelerator, 128, "Ctrl+Opt+1");
    copy_str(s.shortcuts[0].target_monitor_id, 128, "EXT_UUID_AAAA-1111");
    s.shortcuts[0].action = SHORTCUT_INCREASE; s.shortcuts[0].value = 10; s.shortcuts[0].enabled = true;

    copy_str(s.shortcuts[1].id, 64, "s1");
    copy_str(s.shortcuts[1].accelerator, 128, "Ctrl+Opt+2");
    copy_str(s.shortcuts[1].target_monitor_id, 128, "EXT_UUID_AAAA-1111");
    s.shortcuts[1].action = SHORTCUT_DECREASE; s.shortcuts[1].value = 10; s.shortcuts[1].enabled = true;

    copy_str(s.shortcuts[2].id, 64, "s2");
    copy_str(s.shortcuts[2].accelerator, 128, "Cmd+Opt+1");
    copy_str(s.shortcuts[2].target_monitor_id, 128, "EXT_10AC_A0EC_SN_9999");
    s.shortcuts[2].action = SHORTCUT_INCREASE; s.shortcuts[2].value = 10; s.shortcuts[2].enabled = true;

    copy_str(s.shortcuts[3].id, 64, "s3");
    copy_str(s.shortcuts[3].accelerator, 128, "Cmd+Opt+2");
    copy_str(s.shortcuts[3].target_monitor_id, 128, "EXT_10AC_A0EC_SN_9999");
    s.shortcuts[3].action = SHORTCUT_DECREASE; s.shortcuts[3].value = 10; s.shortcuts[3].enabled = true;

    g_settings = &s;

    /* Now Monitor B is UNPLUGGED, and Monitor A reconnects with a serial upgrade! */
    MonitorInfo detected[1];
    memset(detected, 0, sizeof(detected));
    detected[0].vendor = 0x1E6D;
    detected[0].model = 0x5B11;
    copy_str(detected[0].alph_num_serial, 64, "LG12345");
    copy_str(detected[0].cg_uuid, 64, "AAAA-1111");
    copy_str(detected[0].model_name, 128, "LG 27UK");
    detected[0].current_brightness = 65;
    detected[0].has_ddc_read = true;
    build_monitor_ids(&detected[0]);
    ASSERT_STR_EQ(detected[0].hardware_id, "EXT_1E6D_5B11_SN_LG12345");

    sync_detected_monitors_with_settings(detected, 1);

    /* Monitor A's nickname preserved AND both shortcuts upgraded to canonical SN id */
    ASSERT_STR_EQ(detected[0].nickname, "LeftMonitor");
    ASSERT_STR_EQ(s.shortcuts[0].target_monitor_id, "EXT_1E6D_5B11_SN_LG12345");
    ASSERT_STR_EQ(s.shortcuts[1].target_monitor_id, "EXT_1E6D_5B11_SN_LG12345");
    /* Unplugged Monitor B's entry AND both its shortcuts remain completely intact! */
    ASSERT_TRUE(s.known_monitor_count == 2);
    ASSERT_STR_EQ(s.known_monitors[1].nickname, "RightMonitor");
    ASSERT_STR_EQ(s.shortcuts[2].target_monitor_id, "EXT_10AC_A0EC_SN_9999");
    ASSERT_STR_EQ(s.shortcuts[3].target_monitor_id, "EXT_10AC_A0EC_SN_9999");

    /* Verify target matching doesn't accidentally hit Monitor A when targeting unplugged Monitor B */
    ASSERT_TRUE(monitor_matches_target(&detected[0], s.shortcuts[0].target_monitor_id));
    ASSERT_TRUE(!monitor_matches_target(&detected[0], s.shortcuts[2].target_monitor_id));

    /* Verify KnownMonitorView shows Monitor A connected and Monitor B offline */
    pthread_mutex_lock(&g_cs);
    g_monitorCount = 1;
    g_monitors[0] = detected[0];
    pthread_mutex_unlock(&g_cs);
    KnownMonitorView views[MAX_KNOWN_MONITORS];
    int vc = brightness_get_known_monitors(views, MAX_KNOWN_MONITORS);
    ASSERT_TRUE(vc == 2);
    ASSERT_TRUE(views[0].is_connected == true && strcmp(views[0].nickname, "LeftMonitor") == 0);
    ASSERT_TRUE(views[1].is_connected == false && strcmp(views[1].nickname, "RightMonitor") == 0);

    /* Direct brightness & nickname & offline-forget operations */
    ASSERT_TRUE(brightness_set_by_hardware_id("EXT_1E6D_5B11_SN_LG12345", 42));
    ASSERT_TRUE(!brightness_set_by_hardware_id("EXT_10AC_A0EC_SN_9999", 88)); /* offline */
    ASSERT_TRUE(brightness_set_nickname("EXT_1E6D_5B11_SN_LG12345", "  Studio Left  "));
    ASSERT_STR_EQ(s.known_monitors[0].nickname, "Studio Left");
    ASSERT_TRUE(brightness_forget_monitor("EXT_10AC_A0EC_SN_9999"));
    ASSERT_TRUE(s.known_monitor_count == 1);
    /* Shortcut targeting forgotten Monitor B stays preserved! */
    ASSERT_STR_EQ(s.shortcuts[2].target_monitor_id, "EXT_10AC_A0EC_SN_9999");

    pthread_mutex_lock(&g_cs);
    g_monitorCount = 0;
    pthread_mutex_unlock(&g_cs);
    g_settings = NULL;
    printf("  -> PASS\n");
    return 0;
}

static int test_hotkey_parser_and_shared_dedup(void) {
    printf("[TEST] Hotkey parser, formatting, suspend & shared shortcut registration...\n");
    char fmt[64];
    ASSERT_TRUE(hotkeys_format_accel(kVK_UpArrow, controlKey | optionKey, fmt, sizeof(fmt)));
    ASSERT_STR_EQ(fmt, "Ctrl+Opt+Up");
    ASSERT_TRUE(hotkeys_format_accel(kVK_F15, 0, fmt, sizeof(fmt)));
    ASSERT_STR_EQ(fmt, "F15");

    uint32_t mods = 0, vk = 0;
    ASSERT_TRUE(hotkeys_parse_accelerator("Ctrl+Opt+Up", &mods, &vk));
    ASSERT_TRUE(mods == (controlKey | optionKey) && vk == kVK_UpArrow);

    ASSERT_TRUE(hotkeys_parse_accelerator("Cmd\\u002BShift\\u002BF12", &mods, &vk));
    ASSERT_TRUE(mods == (cmdKey | shiftKey) && vk == kVK_F12);

    ASSERT_TRUE(hotkeys_parse_accelerator("F15", &mods, &vk));
    ASSERT_TRUE(mods == 0 && vk == kVK_F15);

    ASSERT_TRUE(hotkeys_parse_accelerator("Ctrl++", &mods, &vk));
    ASSERT_TRUE(mods == controlKey && vk == kVK_ANSI_Equal);

    /* Reject bare typing keys & modifier-only strings */
    ASSERT_TRUE(!hotkeys_parse_accelerator("A", &mods, &vk));
    ASSERT_TRUE(!hotkeys_parse_accelerator("Shift+A", &mods, &vk));
    ASSERT_TRUE(!hotkeys_parse_accelerator("Space", &mods, &vk));
    ASSERT_TRUE(!hotkeys_parse_accelerator("Ctrl+Opt", &mods, &vk));
    ASSERT_TRUE(!hotkeys_parse_accelerator("", &mods, &vk));

    /* Two rules sharing the same accelerator get deduplicated onto the same Carbon slot */
    AppSettings s;
    settings_get_default(&s);
    s.shortcut_count = 2;
    copy_str(s.shortcuts[0].id, 64, "a1");
    copy_str(s.shortcuts[0].accelerator, 128, "Ctrl+Opt+F14");
    copy_str(s.shortcuts[0].target_monitor_id, 128, "MON_1");
    s.shortcuts[0].enabled = true;

    copy_str(s.shortcuts[1].id, 64, "a2");
    copy_str(s.shortcuts[1].accelerator, 128, "Ctrl+Opt+F14");
    copy_str(s.shortcuts[1].target_monitor_id, 128, "MON_2");
    s.shortcuts[1].enabled = true;

    hotkeys_init(&s);
    ASSERT_TRUE(g_regSlotCount == 1);
    ASSERT_TRUE(s.shortcuts[0].is_registered && s.shortcuts[1].is_registered);
    ASSERT_TRUE(s.shortcuts[0].is_shared && s.shortcuts[1].is_shared);
    ASSERT_TRUE(s.shortcuts[0].hotkey_id == s.shortcuts[1].hotkey_id);
    hotkeys_suspend(true);
    ASSERT_TRUE(g_regSlotCount == 0);
    hotkeys_suspend(false);
    ASSERT_TRUE(g_regSlotCount == 1);
    hotkeys_cleanup();
    g_settings = NULL;
    printf("  -> PASS\n");
    return 0;
}

static int test_import_export_validation(void) {
    printf("[TEST] Import/export roundtrip & invalid file rejection...\n");
    const char *dir = get_app_support_dir();
    char exp[1024], bad[1024], emp[1024];
    snprintf(exp, sizeof(exp), "%s/exp.json", dir);
    snprintf(bad, sizeof(bad), "%s/bad.json", dir);
    snprintf(emp, sizeof(emp), "%s/emp.json", dir);

    AppSettings src;
    settings_get_default(&src);
    src.ddc_read_wait_ms = 90;
    src.shortcut_count = 1;
    copy_str(src.shortcuts[0].id, 64, "i1");
    copy_str(src.shortcuts[0].accelerator, 128, "Ctrl+Opt+Right");
    copy_str(src.shortcuts[0].target_monitor_id, 128, "ALL");
    src.shortcuts[0].feature = DDC_FEATURE_VOLUME;
    src.shortcuts[0].action = SHORTCUT_INCREASE;
    src.shortcuts[0].value = 5;
    src.shortcuts[0].enabled = true;
    ASSERT_TRUE(settings_export_to_file(&src, exp));

    AppSettings imp;
    char err[128];
    ASSERT_TRUE(settings_import_from_file(exp, &imp, err, sizeof(err)));
    ASSERT_TRUE(imp.ddc_read_wait_ms == 90);
    ASSERT_TRUE(imp.shortcut_count == 1 && imp.shortcuts[0].feature == DDC_FEATURE_VOLUME);

    /* RGB gain features serialize, parse, and queue cleanly */
    AppSettings rgb_s;
    settings_get_default(&rgb_s);
    rgb_s.shortcut_count = 3;
    for (int ch = 0; ch < 3; ch++) {
        snprintf(rgb_s.shortcuts[ch].id, 64, "rgb-%d", ch);
        snprintf(rgb_s.shortcuts[ch].accelerator, 128, "Ctrl+Opt+F%d", ch + 1);
        copy_str(rgb_s.shortcuts[ch].target_monitor_id, 128, "ALL");
        rgb_s.shortcuts[ch].feature = (DdcFeatureType)(DDC_FEATURE_RED + ch);
        rgb_s.shortcuts[ch].action = (ch == 2) ? SHORTCUT_SET_TO : SHORTCUT_INCREASE;
        rgb_s.shortcuts[ch].value = (ch == 2) ? 85 : 5;
        rgb_s.shortcuts[ch].enabled = true;
    }
    ASSERT_TRUE(settings_export_to_file(&rgb_s, exp));
    ASSERT_TRUE(settings_import_from_file(exp, &imp, err, sizeof(err)));
    ASSERT_TRUE(imp.shortcut_count == 3);
    ASSERT_TRUE(imp.shortcuts[0].feature == DDC_FEATURE_RED);
    ASSERT_TRUE(imp.shortcuts[1].feature == DDC_FEATURE_GREEN);
    ASSERT_TRUE(imp.shortcuts[2].feature == DDC_FEATURE_BLUE && imp.shortcuts[2].value == 85);

    FILE *f = fopen(bad, "wb"); ASSERT_TRUE(f != NULL); fputs("{}", f); fclose(f);
    ASSERT_TRUE(!settings_import_from_file(bad, &imp, err, sizeof(err)));

    f = fopen(emp, "wb"); ASSERT_TRUE(f != NULL); fclose(f);
    ASSERT_TRUE(!settings_import_from_file(emp, &imp, err, sizeof(err)));
    printf("  -> PASS\n");
    return 0;
}

static void *race_worker(void *arg) {
    int id = (int)(intptr_t)arg;
    for (int i = 0; i < 40; i++) {
        if ((i + id) % 2 == 0) {
            AppSettings s;
            settings_get_default(&s);
            s.ddc_read_wait_ms = 20 + id;
            s.shortcut_count = 1;
            copy_str(s.shortcuts[0].id, 64, "race");
            copy_str(s.shortcuts[0].accelerator, 128, "Ctrl+Opt+Up");
            copy_str(s.shortcuts[0].target_monitor_id, 128, "ALL");
            s.shortcuts[0].enabled = true;
            if (!settings_save(&s)) return (void *)(intptr_t)1;
        } else {
            AppSettings s;
            if (!settings_load(&s)) return (void *)(intptr_t)1;
        }
        brightness_adjust_feature("MON_RACE_0", DDC_FEATURE_BRIGHTNESS, SHORTCUT_INCREASE, 1);
    }
    return NULL;
}

static int test_concurrency_and_worker_coalescing(void) {
    printf("[TEST] Multithreaded settings & brightness coalescing race test...\n");
    AppSettings init_s;
    settings_get_default(&init_s);
    ASSERT_TRUE(settings_save(&init_s));

    /* Start real worker thread too to test thread signaling + coalescing */
    pthread_mutex_lock(&g_cs);
    g_workerStop = false;
    g_workPending = false;
    g_refreshRequested = false;
    g_refreshScheduleRetry = false;
    g_monitorCount = 2;
    memset(g_monitors, 0, sizeof(g_monitors));
    copy_str(g_monitors[0].hardware_id, 128, "MON_RACE_0");
    g_monitors[0].current_brightness = 10;
    copy_str(g_monitors[1].hardware_id, 128, "MON_RACE_1");
    g_monitors[1].current_brightness = 80;
    pthread_mutex_unlock(&g_cs);
    ASSERT_TRUE(pthread_create(&g_workerThread, NULL, brightness_worker_proc, NULL) == 0);
    g_workerRunning = true;

    pthread_t th[6];
    for (int i = 0; i < 6; i++) {
        ASSERT_TRUE(pthread_create(&th[i], NULL, race_worker, (void *)(intptr_t)i) == 0);
    }
    for (int i = 0; i < 6; i++) {
        void *ret = NULL;
        pthread_join(th[i], &ret);
        ASSERT_TRUE(ret == NULL);
    }

    /* Rapid adjustments coalesced & clamped properly; MON_RACE_1 untouched! */
    pthread_mutex_lock(&g_cs);
    int b0 = g_monitors[0].current_brightness;
    int b1 = g_monitors[1].current_brightness;
    pthread_mutex_unlock(&g_cs);
    brightness_cleanup();
    ASSERT_TRUE(b0 == 100);
    ASSERT_TRUE(b1 == 80);
    printf("  -> PASS\n");
    return 0;
}

static int test_pill_layout_and_ten_monitors(void) {
    printf("[TEST] Fixed-width pill geometry & 12+ monitor scale test...\n");

    PillLayout l0 = pill_compute_layout(0, 18);
    ASSERT_TRUE(l0.shown == 1 && l0.is_empty && !l0.overflow);
    ASSERT_TRUE(fabs(l0.pill_w - l0.pill_h) < 1e-9);
    ASSERT_TRUE(fabs(l0.img_w - 20.0) < 1e-9 && fabs(l0.img_h - 20.0) < 1e-9);
    ASSERT_TRUE(fabs(l0.status_len - (-2.0)) < 1e-9);

    PillLayout l1 = pill_compute_layout(1, 18);
    ASSERT_TRUE(l1.shown == 1 && !l1.is_empty && !l1.overflow);
    ASSERT_TRUE(fabs(l1.pill_w - l1.pill_h) < 1e-9);
    ASSERT_TRUE(fabs(l1.img_w - 20.0) < 1e-9 && fabs(l1.img_h - 20.0) < 1e-9);
    ASSERT_TRUE(fabs(l1.status_len - (-2.0)) < 1e-9);

    PillLayout l2 = pill_compute_layout(2, 18);
    ASSERT_TRUE(l2.shown == 2 && !l2.overflow);
    ASSERT_TRUE(fabs(l2.img_w - 40.0) < 1e-9 && fabs(l2.pill_w - 38.5) < 1e-9);
    ASSERT_TRUE(fabs(l2.cell_w - 19.25) < 1e-9);
    ASSERT_TRUE(fabs(l2.status_len - 44.0) < 1e-9);

    PillLayout l10 = pill_compute_layout(10, 10);
    ASSERT_TRUE(l10.shown == 10 && !l10.overflow);
    ASSERT_TRUE(fabs(l10.img_w - 200.0) < 1e-9 && fabs(l10.pill_w - 198.5) < 1e-9);
    ASSERT_TRUE(fabs(l10.cell_w - 19.85) < 1e-9);
    ASSERT_TRUE(fabs(l10.status_len - 204.0) < 1e-9);

    PillLayout l12 = pill_compute_layout(12, 18);
    ASSERT_TRUE(l12.shown == 12 && !l12.overflow);
    ASSERT_TRUE(fabs(l12.img_w - 240.0) < 1e-9 && fabs(l12.status_len - 244.0) < 1e-9);

    /* Overflow > max_slots collapses tail into '+N' cell without exceeding cap */
    PillLayout l15 = pill_compute_layout(15, 12);
    ASSERT_TRUE(l15.shown == 12 && l15.overflow && l15.overflow_rem == 4);
    ASSERT_TRUE(fabs(l15.status_len - 244.0) < 1e-9);

    /* Clamp guards */
    PillLayout lClampLow = pill_compute_layout(10, 3);
    ASSERT_TRUE(lClampLow.shown == 10 && !lClampLow.overflow);
    PillLayout lClampHi = pill_compute_layout(40, 999);
    ASSERT_TRUE(lClampHi.shown == MAX_APP_MONITORS && lClampHi.overflow);
    ASSERT_TRUE(lClampHi.overflow_rem == 40 - (MAX_APP_MONITORS - 1));

    /* End-to-end 12 monitors + 70 shortcut rules through settings & brightness engine */
    AppSettings *s = (AppSettings *)calloc(1, sizeof(AppSettings));
    ASSERT_TRUE(s != NULL);
    settings_get_default(s);
    for (int r = 0; r < 70; r++) {
        BrightnessShortcutRule *rule = &s->shortcuts[s->shortcut_count++];
        snprintf(rule->id, sizeof(rule->id), "rule_%d", r);
        snprintf(rule->accelerator, sizeof(rule->accelerator), "Ctrl+Opt+F%d", (r % 12) + 1);
        copy_str(rule->target_monitor_id, sizeof(rule->target_monitor_id), "ALL");
        rule->feature = DDC_FEATURE_BRIGHTNESS;
        rule->action = SHORTCUT_INCREASE;
        rule->value = 5;
        rule->enabled = true;
    }
    ASSERT_TRUE(settings_save(s));

    g_settings = s;
    MonitorInfo *det = (MonitorInfo *)calloc(12, sizeof(MonitorInfo));
    ASSERT_TRUE(det != NULL);
    for (int i = 0; i < 12; i++) {
        snprintf(det[i].hardware_id, sizeof(det[i].hardware_id), "MON_10PLUS_%02d", i);
        snprintf(det[i].model_name, sizeof(det[i].model_name), "Studio %02d", i);
        snprintf(det[i].display_name, sizeof(det[i].display_name), "Studio %02d", i);
        det[i].current_brightness = i * 8; /* 0 .. 88 */
        det[i].max_brightness = 100;
    }
    sync_detected_monitors_with_settings(det, 12);

    pthread_mutex_lock(&g_cs);
    g_monitorCount = 12;
    memset(g_monitors, 0, sizeof(g_monitors));
    memcpy(g_monitors, det, sizeof(MonitorInfo) * 12);
    pthread_mutex_unlock(&g_cs);
    free(det);

    brightness_adjust_feature("ALL", DDC_FEATURE_BRIGHTNESS, SHORTCUT_INCREASE, 10);
    ASSERT_TRUE(brightness_set_by_hardware_id("MON_10PLUS_00", 100));
    ASSERT_TRUE(brightness_set_by_hardware_id("MON_10PLUS_11", 0));

    KnownMonitorView *views = (KnownMonitorView *)calloc(MAX_KNOWN_MONITORS, sizeof(KnownMonitorView));
    ASSERT_TRUE(views != NULL);
    int vn = brightness_get_known_monitors(views, MAX_KNOWN_MONITORS);
    ASSERT_TRUE(vn == 12);
    for (int i = 0; i < vn; i++) {
        ASSERT_TRUE(views[i].is_connected);
        if (strcmp(views[i].hardware_id, "MON_10PLUS_00") == 0) {
            ASSERT_TRUE(views[i].current_brightness == 100);
        } else if (strcmp(views[i].hardware_id, "MON_10PLUS_11") == 0) {
            ASSERT_TRUE(views[i].current_brightness == 0);
        } else {
            int idx = atoi(views[i].hardware_id + 11);
            int expected = idx * 8 + 10;
            if (expected > 100) expected = 100;
            ASSERT_TRUE(views[i].current_brightness == expected);
        }
    }
    free(views);

    AppSettings *reloaded = (AppSettings *)calloc(1, sizeof(AppSettings));
    ASSERT_TRUE(reloaded != NULL);
    ASSERT_TRUE(settings_save(s));
    ASSERT_TRUE(settings_load(reloaded));
    ASSERT_TRUE(reloaded->known_monitor_count == 12);
    ASSERT_TRUE(reloaded->shortcut_count == 70);
    free(reloaded);

    pthread_mutex_lock(&g_cs);
    g_monitorCount = 0;
    memset(g_monitors, 0, sizeof(g_monitors));
    pthread_mutex_unlock(&g_cs);
    g_settings = NULL;
    free(s);

    printf("  -> PASS\n");
    return 0;
}

static int test_native_brightness_push_sync(void) {
    printf("[TEST] Native built-in brightness push sync & echo/rounding guards...\n");
    AppSettings *s = (AppSettings *)calloc(1, sizeof(AppSettings));
    ASSERT_TRUE(s != NULL);
    settings_get_default(s);
    ASSERT_TRUE(settings_save(s));
    g_settings = s;

    MonitorInfo *det = (MonitorInfo *)calloc(2, sizeof(MonitorInfo));
    ASSERT_TRUE(det != NULL);
    copy_str(det[0].hardware_id, sizeof(det[0].hardware_id), "BUILTIN_APPLE_TEST");
    copy_str(det[0].model_name, sizeof(det[0].model_name), "Built-in Display");
    copy_str(det[0].display_name, sizeof(det[0].display_name), "Built-in Display");
    det[0].display_id = 1;
    det[0].is_internal = true;
    det[0].uses_display_services = true;
    det[0].has_ddc_read = true;
    det[0].current_brightness = 50;
    det[0].max_brightness = 100;

    copy_str(det[1].hardware_id, sizeof(det[1].hardware_id), "EXT_DDC_TEST");
    copy_str(det[1].model_name, sizeof(det[1].model_name), "External DDC");
    copy_str(det[1].display_name, sizeof(det[1].display_name), "External DDC");
    det[1].display_id = 2;
    det[1].is_internal = false;
    det[1].uses_display_services = false;
    det[1].current_brightness = 40;
    det[1].max_brightness = 100;

    sync_detected_monitors_with_settings(det, 2);

    pthread_mutex_lock(&g_cs);
    g_monitorCount = 2;
    memset(g_monitors, 0, sizeof(g_monitors));
    memset(g_extra, 0, sizeof(g_extra));
    memset(g_pendingWrite, 0, sizeof(g_pendingWrite));
    memcpy(g_monitors, det, sizeof(MonitorInfo) * 2);
    g_targetBrightness[0] = 50;
    g_targetBrightness[1] = 40;
    pthread_mutex_unlock(&g_cs);
    free(det);

    CGDirectDisplayID native_ids[MAX_APP_MONITORS];
    ASSERT_TRUE(brightness_get_native_display_ids(native_ids, MAX_APP_MONITORS) == 1);
    ASSERT_TRUE(native_ids[0] == 1);

    char hw_id[128] = "";
    /* Same value echo is ignored */
    ASSERT_TRUE(!brightness_apply_native_push(1, 50, 1000, hw_id, sizeof(hw_id)));
    /* Non-native external DDC ID is ignored */
    ASSERT_TRUE(!brightness_apply_native_push(2, 75, 1000, hw_id, sizeof(hw_id)));

    /* Keyboard notch push (50 -> 56) updates live + target + known settings */
    ASSERT_TRUE(brightness_apply_native_push(1, 56, 1000, hw_id, sizeof(hw_id)));
    ASSERT_TRUE(strcmp(hw_id, "BUILTIN_APPLE_TEST") == 0);
    ASSERT_TRUE(g_monitors[0].current_brightness == 56);
    ASSERT_TRUE(g_targetBrightness[0] == 56);

    KnownMonitorView views[4];
    int vn = brightness_get_known_monitors(views, 4);
    ASSERT_TRUE(vn >= 1);
    bool found = false;
    for (int i = 0; i < vn; i++) {
        if (strcmp(views[i].hardware_id, "BUILTIN_APPLE_TEST") == 0) {
            ASSERT_TRUE(views[i].current_brightness == 56);
            found = true;
        }
    }
    ASSERT_TRUE(found);

    /* Pending in-app write blocks stale push updates */
    pthread_mutex_lock(&g_cs);
    g_pendingWrite[0] = true;
    g_extra[0].last_native_write_ms = 2000;
    g_monitors[0].current_brightness = 80;
    g_targetBrightness[0] = 80;
    pthread_mutex_unlock(&g_cs);
    ASSERT_TRUE(!brightness_apply_native_push(1, 62, 2020, hw_id, sizeof(hw_id)));

    /* After write lands, +/-1% float quantization within 150ms is suppressed */
    pthread_mutex_lock(&g_cs);
    g_pendingWrite[0] = false;
    pthread_mutex_unlock(&g_cs);
    ASSERT_TRUE(!brightness_apply_native_push(1, 79, 2050, hw_id, sizeof(hw_id)));
    ASSERT_TRUE(g_monitors[0].current_brightness == 80);

    /* Larger real key change within 150ms or any change after 150ms applies immediately */
    ASSERT_TRUE(brightness_apply_native_push(1, 79, 2200, hw_id, sizeof(hw_id)));
    ASSERT_TRUE(g_monitors[0].current_brightness == 79);

    /* Built-in display rejects nicknames; external display accepts nicknames */
    ASSERT_TRUE(!brightness_set_nickname("BUILTIN_APPLE_TEST", "Laptop"));
    ASSERT_STR_EQ(g_monitors[0].nickname, "");
    ASSERT_STR_EQ(g_monitors[0].display_name, "Built-in Display");
    ASSERT_TRUE(brightness_set_nickname("EXT_DDC_TEST", "SideMonitor"));
    ASSERT_STR_EQ(g_monitors[1].nickname, "SideMonitor");

    pthread_mutex_lock(&g_cs);
    g_monitorCount = 0;
    memset(g_monitors, 0, sizeof(g_monitors));
    pthread_mutex_unlock(&g_cs);
    g_settings = NULL;
    free(s);

    printf("  -> PASS\n");
    return 0;
}

static int test_sliders_gamma_presets_schedules_and_pruning(void) {
    printf("[TEST] Custom sliders, gamma LUT math, app presets, schedules & ghost pruning...\n");

    /* 1. Gamma LUT math: Darkroom = red inverted, G=0, B=0; scale at 50% */
    ASSERT_STR_EQ(gamma_filter_name(GAMMA_FILTER_DARKROOM), "Darkroom (Red Invert)");
    CGGammaValue r[256], g[256], b[256];
    gamma_build_table(GAMMA_FILTER_DARKROOM, 50, r, g, b);
    ASSERT_TRUE(fabsf(r[0] - 0.5f) < 0.001f);
    ASSERT_TRUE(fabsf(r[255] - 0.0f) < 0.001f);
    ASSERT_TRUE(g[0] == 0.0f && g[128] == 0.0f && b[255] == 0.0f);

    /* 2. Settings roundtrip for EnabledSliders, AppPresets, DdcSchedules, EnableSystemColorFilters */
    AppSettings *s = (AppSettings *)calloc(1, sizeof(AppSettings));
    AppSettings *loaded = (AppSettings *)calloc(1, sizeof(AppSettings));
    ASSERT_TRUE(s != NULL && loaded != NULL);
    settings_get_default(s);
    s->enable_system_color_filters = true;
    s->known_monitor_count = 2;
    copy_str(s->known_monitors[0].hardware_id, 128, "EXT_MON_A");
    copy_str(s->known_monitors[0].system_model_name, 128, "Monitor A");
    s->known_monitors[0].enabled_sliders = SLIDER_BRIGHTNESS | SLIDER_CONTRAST | SLIDER_RED;
    s->known_monitors[0].gamma_filter = GAMMA_FILTER_DARKROOM;
    s->known_monitors[0].gamma_dim_pct = 75;

    copy_str(s->known_monitors[1].hardware_id, 128, "EXT_GHOST");
    copy_str(s->known_monitors[1].system_model_name, 128, "Ghost Display");
    s->known_monitors[1].enabled_sliders = SLIDER_BRIGHTNESS;
    s->known_monitors[1].gamma_dim_pct = 100;

    s->app_preset_count = 1;
    copy_str(s->app_presets[0].id, 64, "p1");
    copy_str(s->app_presets[0].bundle_id, 128, "com.adobe.Photoshop");
    copy_str(s->app_presets[0].app_name, 128, "Photoshop");
    copy_str(s->app_presets[0].target_monitor_id, 128, "EXT_MON_A");
    s->app_presets[0].brightness = 80;
    s->app_presets[0].contrast = 65;
    s->app_presets[0].gamma_filter = GAMMA_FILTER_NONE;
    s->app_presets[0].disable_night_shift = true;
    s->app_presets[0].enabled = true;

    s->schedule_count = 1;
    copy_str(s->schedules[0].id, 64, "sc1");
    s->schedules[0].hour = 22;
    s->schedules[0].minute = 30;
    s->schedules[0].days_mask = 0x7F;
    copy_str(s->schedules[0].target_monitor_id, 128, "EXT_MON_A");
    s->schedules[0].brightness = 25;
    s->schedules[0].contrast = -1;
    s->schedules[0].gamma_filter = GAMMA_FILTER_WARM_EMBER;
    s->schedules[0].enabled = true;

    ASSERT_TRUE(settings_save(s));
    ASSERT_TRUE(settings_load(loaded));
    ASSERT_TRUE(loaded->enable_system_color_filters == true);
    ASSERT_TRUE(loaded->known_monitors[0].enabled_sliders == (SLIDER_BRIGHTNESS | SLIDER_CONTRAST | SLIDER_RED));
    ASSERT_TRUE(loaded->known_monitors[0].gamma_filter == GAMMA_FILTER_DARKROOM);
    ASSERT_TRUE(loaded->known_monitors[0].gamma_dim_pct == 75);
    ASSERT_TRUE(loaded->app_preset_count == 1);
    ASSERT_STR_EQ(loaded->app_presets[0].bundle_id, "com.adobe.Photoshop");
    ASSERT_TRUE(loaded->app_presets[0].brightness == 80 && loaded->app_presets[0].disable_night_shift);
    ASSERT_TRUE(loaded->schedule_count == 1);
    ASSERT_TRUE(loaded->schedules[0].hour == 22 && loaded->schedules[0].minute == 30);

    /* 3. Schedule next-fire calculation */
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = 2026 - 1900; tmv.tm_mon = 11; tmv.tm_mday = 20;
    tmv.tm_hour = 22; tmv.tm_min = 0; tmv.tm_sec = 0; tmv.tm_isdst = -1;
    time_t now_t = mktime(&tmv);
    int fireIdx[4] = {0};
    int fireCnt = 0;
    int delay = schedule_compute_next_delay_sec(loaded, now_t, fireIdx, 4, &fireCnt);
    ASSERT_TRUE(delay == 1800 && fireCnt == 1 && fireIdx[0] == 0);

    /* 4. Ghost pruning: EXT_GHOST is offline & uncustomized, so syncing Monitor A prunes EXT_GHOST */
    g_settings = loaded;
    MonitorInfo det[1];
    memset(&det[0], 0, sizeof(det[0]));
    copy_str(det[0].hardware_id, 128, "EXT_MON_A");
    copy_str(det[0].model_name, 128, "Monitor A");
    det[0].current_brightness = 55;
    det[0].has_ddc_read = true;
    sync_detected_monitors_with_settings(det, 1);
    ASSERT_TRUE(loaded->known_monitor_count == 1);
    ASSERT_STR_EQ(loaded->known_monitors[0].hardware_id, "EXT_MON_A");

    /* 5. App preset activation, slider mask updates & software dim */
    pthread_mutex_lock(&g_cs);
    g_monitorCount = 1;
    memset(g_monitors, 0, sizeof(g_monitors));
    g_monitors[0] = det[0];
    pthread_mutex_unlock(&g_cs);
    ASSERT_TRUE(brightness_set_monitor_sliders_mask("EXT_MON_A", SLIDER_BRIGHTNESS | SLIDER_GAMMA_DIM));
    ASSERT_TRUE(g_monitors[0].enabled_sliders == (SLIDER_BRIGHTNESS | SLIDER_GAMMA_DIM));
    ASSERT_TRUE(brightness_set_extra_slider("EXT_MON_A", DDC_FEATURE_GAMMA_DIM, 60));
    ASSERT_TRUE(g_monitors[0].gamma_dim_pct == 60);
    ASSERT_TRUE(app_preset_on_app_activated("com.adobe.Photoshop"));
    ASSERT_TRUE(g_monitors[0].current_brightness == 80);
    ASSERT_TRUE(g_monitors[0].gamma_filter == GAMMA_FILTER_NONE);

    pthread_mutex_lock(&g_cs);
    g_monitorCount = 0;
    memset(g_monitors, 0, sizeof(g_monitors));
    pthread_mutex_unlock(&g_cs);
    g_settings = NULL;
    free(s);
    free(loaded);
    printf("  -> PASS\n");
    return 0;
}

int main(void) {
    const char *baseTmp = getenv("TMPDIR");
    if (!baseTmp || !*baseTmp) baseTmp = ".";
    char tmpDir[1024];
    snprintf(tmpDir, sizeof(tmpDir), "%s/m1ddc_gui_test_XXXXXX", baseTmp);
    char *created = mkdtemp(tmpDir);
    if (!created) return 1;
    setenv("M1DDC_GUI_TEST_DIR", created, 1);

    int rc = 0;
    rc |= test_ddc_scaling_and_math();
    rc |= test_json_and_unicode_escapes();
    rc |= test_tandem_unplug_persistence_and_id_upgrade();
    rc |= test_hotkey_parser_and_shared_dedup();
    rc |= test_import_export_validation();
    rc |= test_concurrency_and_worker_coalescing();
    rc |= test_pill_layout_and_ten_monitors();
    rc |= test_native_brightness_push_sync();
    rc |= test_sliders_gamma_presets_schedules_and_pruning();

    /* Clean up scratch test dir */
    char cmd[1200];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", created);
    system(cmd);

    if (rc == 0) printf("\n[ALL UNIT & RACE TESTS PASSED]\n");
    else printf("\n[TESTS FAILED]\n");
    return rc;
}

#endif /* M1DDC_GUI_TEST */
