/* hypr-input -- Unified Wayland virtual pointer + virtual keyboard driver.
 *
 * Speaks BOTH zwlr_virtual_pointer_manager_v1 (v2) and
 * zwp_virtual_keyboard_manager_v1 (v1, via libxkbcommon) over a single
 * Wayland connection. This enables atomic modifier+pointer actions
 * (e.g. Ctrl+Click, Shift+Drag), low-latency batched input in --daemon mode,
 * and reliable key/button release on EOF/SIGTERM/SIGINT.
 *
 * Modes:
 *   1. Daemon mode:
 *        hypr-input --daemon
 *      Connects once, uploads a clean US XKB keymap, roundtrips, prints
 *      "READY\n" to stdout, and reads newline-delimited commands from stdin,
 *      replying "OK\n" or "ERR <msg>\n" after flushing + roundtrip.
 *
 *      Daemon commands:
 *        MOVE <x> <y> <x_extent> <y_extent>
 *        CLICK <btn> [count]
 *        BTN_DOWN <btn>
 *        BTN_UP <btn>
 *        SCROLL <axis> <steps> [value120]
 *        KEY_DOWN <key>
 *        KEY_UP <key>
 *        KEY_TAP <k1> [k2 ...]
 *        TYPE_ASCII <hex>
 *        SLEEP <ms>
 *        RELEASE_ALL
 *        PING
 *        QUIT
 *
 *   2. One-shot CLI mode:
 *        hypr-input <cmd> [args...] [<cmd> [args...] ...]
 *      Command names are case-insensitive (also accepts `down`/`up` for
 *      `BTN_DOWN`/`BTN_UP` and `type <text>` for raw ASCII typing).
 */

#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#include "virtual-keyboard-unstable-v1-client.h"
#include "wlr-virtual-pointer-v1-client.h"

#define MAX_HELD_BTNS 64
#define MAX_HELD_KEYS 128
#define MAX_CMD_TOKENS 64
#define CLICK_HOLD_MS 20
#define CLICK_GAP_MS 50
#define KEY_TAP_HOLD_MS 15
#define TYPE_HOLD_MS 2
#define TYPE_GAP_MS 2

/* Linux input button codes */
#define LINUX_BTN_LEFT   0x110u
#define LINUX_BTN_RIGHT  0x111u
#define LINUX_BTN_MIDDLE 0x112u
#define LINUX_BTN_SIDE   0x113u
#define LINUX_BTN_EXTRA  0x114u

static struct wl_display *g_display = NULL;
static struct wl_registry *g_registry = NULL;
static struct wl_seat *g_seat = NULL;
static struct zwlr_virtual_pointer_manager_v1 *g_vp_mgr = NULL;
static struct zwlr_virtual_pointer_v1 *g_vp = NULL;
static struct zwp_virtual_keyboard_manager_v1 *g_vk_mgr = NULL;
static struct zwp_virtual_keyboard_v1 *g_vk = NULL;

static struct xkb_context *g_xkb_ctx = NULL;
static struct xkb_keymap *g_xkb_keymap = NULL;
static struct xkb_state *g_xkb_state = NULL;

static uint32_t g_shift_l_evdev = 42;
static uint32_t g_shift_r_evdev = 54;

static uint32_t g_held_btns[MAX_HELD_BTNS];
static size_t g_held_btn_count = 0;

static uint32_t g_held_keys[MAX_HELD_KEYS];
static size_t g_held_key_count = 0;

static uint32_t g_last_depressed = 0;
static uint32_t g_last_latched = 0;
static uint32_t g_last_locked = 0;
static uint32_t g_last_group = 0;

static volatile sig_atomic_t g_stop_requested = 0;
static int g_sig_pipe[2] = { -1, -1 };

static void on_signal(int sig) {
    (void)sig;
    int saved_errno = errno;
    g_stop_requested = 1;
    if (g_sig_pipe[1] >= 0) {
        uint8_t b = 1;
        if (write(g_sig_pipe[1], &b, 1) < 0) {
            /* Best-effort wakeup; pipe may already contain unread bytes. */
        }
    }
    errno = saved_errno;
}

static int install_signal_handlers(void) {
    if (pipe2(g_sig_pipe, O_NONBLOCK | O_CLOEXEC) < 0) {
        fprintf(stderr, "hypr-input: failed to create signal pipe: %s\n", strerror(errno));
        return -1;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Do NOT set SA_RESTART so blocking syscalls interrupt promptly */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    return 0;
}

static void cleanup_signal_pipe(void) {
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    if (g_sig_pipe[0] >= 0) {
        close(g_sig_pipe[0]);
        g_sig_pipe[0] = -1;
    }
    if (g_sig_pipe[1] >= 0) {
        close(g_sig_pipe[1]);
        g_sig_pipe[1] = -1;
    }
}

static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}

static void sleep_ms_interruptible(long ms) {
    if (ms <= 0 || g_stop_requested) {
        return;
    }
    struct timespec now, end;
    clock_gettime(CLOCK_MONOTONIC, &now);
    end.tv_sec = now.tv_sec + ms / 1000;
    end.tv_nsec = now.tv_nsec + (ms % 1000) * 1000000L;
    if (end.tv_nsec >= 1000000000L) {
        end.tv_sec += 1;
        end.tv_nsec -= 1000000000L;
    }
    while (!g_stop_requested) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        long sec = (long)(end.tv_sec - now.tv_sec);
        long nsec = end.tv_nsec - now.tv_nsec;
        if (nsec < 0) {
            sec -= 1;
            nsec += 1000000000L;
        }
        if (sec < 0 || (sec == 0 && nsec <= 0)) {
            break;
        }
        struct timespec rem = { .tv_sec = sec, .tv_nsec = nsec };
        if (g_sig_pipe[0] >= 0) {
            struct pollfd pfd = { .fd = g_sig_pipe[0], .events = POLLIN, .revents = 0 };
            int r = ppoll(&pfd, 1, &rem, NULL);
            if (r >= 0) {
                break; /* Signal pipe readable or timeout expired */
            }
            if (errno != EINTR) {
                break;
            }
        } else {
            if (nanosleep(&rem, NULL) == 0 || errno != EINTR) {
                break;
            }
        }
    }
}

static void reg_global(void *data, struct wl_registry *r, uint32_t name,
                       const char *iface, uint32_t version) {
    (void)data;
    if (strcmp(iface, wl_seat_interface.name) == 0 && !g_seat) {
        g_seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
    } else if (strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name) == 0 && !g_vp_mgr) {
        uint32_t v = version < 2 ? version : 2;
        g_vp_mgr = wl_registry_bind(r, name, &zwlr_virtual_pointer_manager_v1_interface, v);
    } else if (strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0 && !g_vk_mgr) {
        g_vk_mgr = wl_registry_bind(r, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
    }
}

static void reg_remove(void *data, struct wl_registry *r, uint32_t name) {
    (void)data;
    (void)r;
    (void)name;
}

static const struct wl_registry_listener g_reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

static int create_shm_fd(const void *buf, size_t len) {
    int fd = -1;
#ifdef MFD_CLOEXEC
    fd = memfd_create("hypr-input-keymap", MFD_CLOEXEC);
#endif
    if (fd < 0) {
        char tmpl[] = "/tmp/hypr-input-keymap-XXXXXX";
        fd = mkstemp(tmpl);
        if (fd < 0) {
            return -1;
        }
        unlink(tmpl);
        int flags = fcntl(fd, F_GETFD);
        if (flags >= 0) {
            fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    }

    const uint8_t *p = (const uint8_t *)buf;
    size_t remaining = len;
    while (remaining > 0) {
        ssize_t n = write(fd, p, remaining);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        p += (size_t)n;
        remaining -= (size_t)n;
    }

    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ---------------- Held Button & Key Tracking ---------------- */

static bool is_btn_held(uint32_t code) {
    for (size_t i = 0; i < g_held_btn_count; i++) {
        if (g_held_btns[i] == code) {
            return true;
        }
    }
    return false;
}

static void track_btn_down(uint32_t code) {
    if (is_btn_held(code)) {
        return;
    }
    if (g_held_btn_count < MAX_HELD_BTNS) {
        g_held_btns[g_held_btn_count++] = code;
    }
}

static bool track_btn_up(uint32_t code) {
    for (size_t i = 0; i < g_held_btn_count; i++) {
        if (g_held_btns[i] == code) {
            memmove(&g_held_btns[i], &g_held_btns[i + 1],
                    (g_held_btn_count - i - 1) * sizeof(g_held_btns[0]));
            g_held_btn_count--;
            return true;
        }
    }
    return false;
}

static bool is_key_held(uint32_t evdev) {
    for (size_t i = 0; i < g_held_key_count; i++) {
        if (g_held_keys[i] == evdev) {
            return true;
        }
    }
    return false;
}

static bool is_shift_held(void) {
    return is_key_held(g_shift_l_evdev) || is_key_held(g_shift_r_evdev);
}

static void track_key_down(uint32_t evdev) {
    if (is_key_held(evdev)) {
        return;
    }
    if (g_held_key_count < MAX_HELD_KEYS) {
        g_held_keys[g_held_key_count++] = evdev;
    }
}

static bool track_key_up(uint32_t evdev) {
    for (size_t i = 0; i < g_held_key_count; i++) {
        if (g_held_keys[i] == evdev) {
            memmove(&g_held_keys[i], &g_held_keys[i + 1],
                    (g_held_key_count - i - 1) * sizeof(g_held_keys[0]));
            g_held_key_count--;
            return true;
        }
    }
    return false;
}

/* ---------------- Low-Level Event Helpers ---------------- */

static void sync_modifiers(bool force) {
    if (!g_vk || !g_xkb_state) {
        return;
    }
    uint32_t depressed = xkb_state_serialize_mods(g_xkb_state, XKB_STATE_MODS_DEPRESSED);
    uint32_t latched = xkb_state_serialize_mods(g_xkb_state, XKB_STATE_MODS_LATCHED);
    uint32_t locked = xkb_state_serialize_mods(g_xkb_state, XKB_STATE_MODS_LOCKED);
    uint32_t group = xkb_state_serialize_layout(g_xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);

    if (force || depressed != g_last_depressed || latched != g_last_latched ||
        locked != g_last_locked || group != g_last_group) {
        zwp_virtual_keyboard_v1_modifiers(g_vk, depressed, latched, locked, group);
        g_last_depressed = depressed;
        g_last_latched = latched;
        g_last_locked = locked;
        g_last_group = group;
    }
}

static bool key_press_evdev(uint32_t evdev) {
    if (is_key_held(evdev)) {
        return false;
    }
    zwp_virtual_keyboard_v1_key(g_vk, now_ms(), evdev, WL_KEYBOARD_KEY_STATE_PRESSED);
    track_key_down(evdev);
    xkb_state_update_key(g_xkb_state, evdev + 8, XKB_KEY_DOWN);
    sync_modifiers(false);
    return true;
}

static void key_release_evdev(uint32_t evdev) {
    bool was_held = track_key_up(evdev);
    zwp_virtual_keyboard_v1_key(g_vk, now_ms(), evdev, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (was_held) {
        xkb_state_update_key(g_xkb_state, evdev + 8, XKB_KEY_UP);
        sync_modifiers(false);
    }
}

static void btn_press_code(uint32_t code) {
    if (is_btn_held(code)) {
        return;
    }
    zwlr_virtual_pointer_v1_button(g_vp, now_ms(), code, WL_POINTER_BUTTON_STATE_PRESSED);
    zwlr_virtual_pointer_v1_frame(g_vp);
    track_btn_down(code);
}

static void btn_release_code(uint32_t code) {
    track_btn_up(code);
    zwlr_virtual_pointer_v1_button(g_vp, now_ms(), code, WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_frame(g_vp);
}

static int flush_and_roundtrip(void) {
    if (!g_display) {
        return -1;
    }
    if (wl_display_get_error(g_display) != 0) {
        return -1;
    }
    if (wl_display_flush(g_display) < 0 && errno != EAGAIN) {
        return -1;
    }
    if (wl_display_roundtrip(g_display) < 0) {
        return -1;
    }
    if (wl_display_get_error(g_display) != 0) {
        return -1;
    }
    return 0;
}

static int release_all_inputs(void) {
    if (!g_display || wl_display_get_error(g_display) != 0) {
        g_held_btn_count = 0;
        g_held_key_count = 0;
        return -1;
    }

    while (g_held_btn_count > 0) {
        uint32_t code = g_held_btns[g_held_btn_count - 1];
        g_held_btn_count--;
        if (g_vp) {
            zwlr_virtual_pointer_v1_button(g_vp, now_ms(), code, WL_POINTER_BUTTON_STATE_RELEASED);
            zwlr_virtual_pointer_v1_frame(g_vp);
        }
    }

    while (g_held_key_count > 0) {
        uint32_t evdev = g_held_keys[g_held_key_count - 1];
        g_held_key_count--;
        if (g_vk) {
            zwp_virtual_keyboard_v1_key(g_vk, now_ms(), evdev, WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        if (g_xkb_state) {
            xkb_state_update_key(g_xkb_state, evdev + 8, XKB_KEY_UP);
        }
    }

    /* Reset xkb_state cleanly so locked modifiers (e.g. CapsLock) cannot stay stuck. */
    if (g_xkb_keymap) {
        struct xkb_state *fresh = xkb_state_new(g_xkb_keymap);
        if (fresh) {
            if (g_xkb_state) {
                xkb_state_unref(g_xkb_state);
            }
            g_xkb_state = fresh;
        }
    }
    sync_modifiers(true);
    return flush_and_roundtrip();
}

/* ---------------- Parsing & Key Resolution ---------------- */

static bool parse_long_strict(const char *s, long *out) {
    if (!s || !*s) {
        return false;
    }
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0') {
        return false;
    }
    *out = v;
    return true;
}

static bool parse_button(const char *s, uint32_t *out) {
    if (!s || !*s) {
        return false;
    }
    if (strcasecmp(s, "left") == 0) {
        *out = LINUX_BTN_LEFT;
        return true;
    }
    if (strcasecmp(s, "right") == 0) {
        *out = LINUX_BTN_RIGHT;
        return true;
    }
    if (strcasecmp(s, "middle") == 0) {
        *out = LINUX_BTN_MIDDLE;
        return true;
    }
    if (strcasecmp(s, "side") == 0 || strcasecmp(s, "back") == 0) {
        *out = LINUX_BTN_SIDE;
        return true;
    }
    if (strcasecmp(s, "extra") == 0 || strcasecmp(s, "forward") == 0) {
        *out = LINUX_BTN_EXTRA;
        return true;
    }
    long v = 0;
    if (!parse_long_strict(s, &v) || v < 0 || v > 0xffff) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static bool parse_axis(const char *s, uint32_t *out) {
    if (!s || !*s) {
        return false;
    }
    if (strcasecmp(s, "vertical") == 0 || strcasecmp(s, "v") == 0) {
        *out = WL_POINTER_AXIS_VERTICAL_SCROLL;
        return true;
    }
    if (strcasecmp(s, "horizontal") == 0 || strcasecmp(s, "h") == 0) {
        *out = WL_POINTER_AXIS_HORIZONTAL_SCROLL;
        return true;
    }
    long v = 0;
    if (!parse_long_strict(s, &v) || (v != 0 && v != 1)) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

typedef struct {
    const char *alias;
    xkb_keysym_t sym;
} KeyAlias;

static const KeyAlias g_key_aliases[] = {
    /* Modifiers */
    { "ctrl",          XKB_KEY_Control_L },
    { "control",       XKB_KEY_Control_L },
    { "lctrl",         XKB_KEY_Control_L },
    { "ctrl_l",        XKB_KEY_Control_L },
    { "control_l",     XKB_KEY_Control_L },
    { "leftctrl",      XKB_KEY_Control_L },
    { "left_ctrl",     XKB_KEY_Control_L },
    { "leftcontrol",   XKB_KEY_Control_L },
    { "left_control",  XKB_KEY_Control_L },
    { "rctrl",         XKB_KEY_Control_R },
    { "ctrl_r",        XKB_KEY_Control_R },
    { "control_r",     XKB_KEY_Control_R },
    { "rightctrl",     XKB_KEY_Control_R },
    { "right_ctrl",    XKB_KEY_Control_R },
    { "rightcontrol",  XKB_KEY_Control_R },
    { "right_control", XKB_KEY_Control_R },

    { "shift",         XKB_KEY_Shift_L },
    { "lshift",        XKB_KEY_Shift_L },
    { "shift_l",       XKB_KEY_Shift_L },
    { "leftshift",     XKB_KEY_Shift_L },
    { "left_shift",    XKB_KEY_Shift_L },
    { "rshift",        XKB_KEY_Shift_R },
    { "shift_r",       XKB_KEY_Shift_R },
    { "rightshift",    XKB_KEY_Shift_R },
    { "right_shift",   XKB_KEY_Shift_R },

    { "alt",           XKB_KEY_Alt_L },
    { "lalt",          XKB_KEY_Alt_L },
    { "alt_l",         XKB_KEY_Alt_L },
    { "leftalt",       XKB_KEY_Alt_L },
    { "left_alt",      XKB_KEY_Alt_L },
    { "option",        XKB_KEY_Alt_L },
    { "ralt",          XKB_KEY_Alt_R },
    { "alt_r",         XKB_KEY_Alt_R },
    { "rightalt",      XKB_KEY_Alt_R },
    { "right_alt",     XKB_KEY_Alt_R },
    { "altgr",         XKB_KEY_Alt_R },

    { "super",         XKB_KEY_Super_L },
    { "logo",          XKB_KEY_Super_L },
    { "meta",          XKB_KEY_Super_L },
    { "win",           XKB_KEY_Super_L },
    { "windows",       XKB_KEY_Super_L },
    { "cmd",           XKB_KEY_Super_L },
    { "command",       XKB_KEY_Super_L },
    { "lsuper",        XKB_KEY_Super_L },
    { "super_l",       XKB_KEY_Super_L },
    { "meta_l",        XKB_KEY_Super_L },
    { "lwin",          XKB_KEY_Super_L },
    { "win_l",         XKB_KEY_Super_L },
    { "rsuper",        XKB_KEY_Super_R },
    { "super_r",       XKB_KEY_Super_R },
    { "meta_r",        XKB_KEY_Super_R },
    { "rwin",          XKB_KEY_Super_R },
    { "win_r",         XKB_KEY_Super_R },

    { "caps",          XKB_KEY_Caps_Lock },
    { "capslock",      XKB_KEY_Caps_Lock },
    { "caps_lock",     XKB_KEY_Caps_Lock },
    { "numlock",       XKB_KEY_Num_Lock },
    { "num_lock",      XKB_KEY_Num_Lock },
    { "scrolllock",    XKB_KEY_Scroll_Lock },
    { "scroll_lock",   XKB_KEY_Scroll_Lock },

    /* Control / Navigation / Editing */
    { "enter",         XKB_KEY_Return },
    { "return",        XKB_KEY_Return },
    { "ret",           XKB_KEY_Return },
    { "cr",            XKB_KEY_Return },
    { "kp_enter",      XKB_KEY_KP_Enter },
    { "esc",           XKB_KEY_Escape },
    { "escape",        XKB_KEY_Escape },
    { "backspace",     XKB_KEY_BackSpace },
    { "bs",            XKB_KEY_BackSpace },
    { "back_space",    XKB_KEY_BackSpace },
    { "tab",           XKB_KEY_Tab },
    { "space",         XKB_KEY_space },
    { "spacebar",      XKB_KEY_space },
    { "delete",        XKB_KEY_Delete },
    { "del",           XKB_KEY_Delete },
    { "insert",        XKB_KEY_Insert },
    { "ins",           XKB_KEY_Insert },
    { "home",          XKB_KEY_Home },
    { "end",           XKB_KEY_End },
    { "pageup",        XKB_KEY_Page_Up },
    { "page_up",       XKB_KEY_Page_Up },
    { "pgup",          XKB_KEY_Page_Up },
    { "prior",         XKB_KEY_Page_Up },
    { "pagedown",      XKB_KEY_Page_Down },
    { "page_down",     XKB_KEY_Page_Down },
    { "pgdn",          XKB_KEY_Page_Down },
    { "pgdown",        XKB_KEY_Page_Down },
    { "next",          XKB_KEY_Page_Down },
    { "up",            XKB_KEY_Up },
    { "arrowup",       XKB_KEY_Up },
    { "arrow_up",      XKB_KEY_Up },
    { "down",          XKB_KEY_Down },
    { "arrowdown",     XKB_KEY_Down },
    { "arrow_down",    XKB_KEY_Down },
    { "left",          XKB_KEY_Left },
    { "arrowleft",     XKB_KEY_Left },
    { "arrow_left",    XKB_KEY_Left },
    { "right",         XKB_KEY_Right },
    { "arrowright",    XKB_KEY_Right },
    { "arrow_right",   XKB_KEY_Right },
    { "print",         XKB_KEY_Print },
    { "printscreen",   XKB_KEY_Print },
    { "print_screen",  XKB_KEY_Print },
    { "prtsc",         XKB_KEY_Print },
    { "pause",         XKB_KEY_Pause },
    { "break",         XKB_KEY_Pause },
    { "menu",          XKB_KEY_Menu },
    { "apps",          XKB_KEY_Menu },
    { "contextmenu",   XKB_KEY_Menu },

    /* Function keys */
    { "f1",            XKB_KEY_F1 },
    { "f2",            XKB_KEY_F2 },
    { "f3",            XKB_KEY_F3 },
    { "f4",            XKB_KEY_F4 },
    { "f5",            XKB_KEY_F5 },
    { "f6",            XKB_KEY_F6 },
    { "f7",            XKB_KEY_F7 },
    { "f8",            XKB_KEY_F8 },
    { "f9",            XKB_KEY_F9 },
    { "f10",           XKB_KEY_F10 },
    { "f11",           XKB_KEY_F11 },
    { "f12",           XKB_KEY_F12 },
    { "f13",           XKB_KEY_F13 },
    { "f14",           XKB_KEY_F14 },
    { "f15",           XKB_KEY_F15 },
    { "f16",           XKB_KEY_F16 },
    { "f17",           XKB_KEY_F17 },
    { "f18",           XKB_KEY_F18 },
    { "f19",           XKB_KEY_F19 },
    { "f20",           XKB_KEY_F20 },
    { "f21",           XKB_KEY_F21 },
    { "f22",           XKB_KEY_F22 },
    { "f23",           XKB_KEY_F23 },
    { "f24",           XKB_KEY_F24 },

    /* Common punctuation aliases */
    { "hyphen",        XKB_KEY_minus },
    { "equals",        XKB_KEY_equal },
    { "dot",           XKB_KEY_period },
    { "backtick",      XKB_KEY_grave },
    { "quote",         XKB_KEY_apostrophe },
    { "doublequote",   XKB_KEY_quotedbl },
    { "pipe",          XKB_KEY_bar },
    { "tilde",         XKB_KEY_asciitilde },
};

static bool resolve_keysym_to_evdev(xkb_keysym_t sym, uint32_t *evdev_out, bool *needs_shift_out) {
    if (!g_xkb_keymap || sym == XKB_KEY_NoSymbol) {
        return false;
    }
    xkb_keycode_t min_kc = xkb_keymap_min_keycode(g_xkb_keymap);
    xkb_keycode_t max_kc = xkb_keymap_max_keycode(g_xkb_keymap);
    if (min_kc < 8) {
        min_kc = 8;
    }

    for (xkb_level_index_t level = 0; level <= 1; level++) {
        for (xkb_keycode_t kc = min_kc; kc <= max_kc; kc++) {
            const xkb_keysym_t *syms = NULL;
            int nsyms = xkb_keymap_key_get_syms_by_level(g_xkb_keymap, kc, 0, level, &syms);
            for (int i = 0; i < nsyms; i++) {
                if (syms[i] == sym) {
                    *evdev_out = (uint32_t)(kc - 8);
                    *needs_shift_out = (level == 1);
                    return true;
                }
            }
        }
    }
    return false;
}

static xkb_keysym_t lookup_key_sym(const char *name) {
    if (!name || !*name) {
        return XKB_KEY_NoSymbol;
    }
    xkb_keysym_t sym = XKB_KEY_NoSymbol;

    for (size_t i = 0; i < sizeof(g_key_aliases) / sizeof(g_key_aliases[0]); i++) {
        if (strcasecmp(name, g_key_aliases[i].alias) == 0) {
            sym = g_key_aliases[i].sym;
            break;
        }
    }

    if (sym == XKB_KEY_NoSymbol && name[1] == '\0') {
        unsigned char c = (unsigned char)name[0];
        if (c >= 0x20 && c <= 0x7e) {
            sym = xkb_utf32_to_keysym((uint32_t)c);
        }
    }

    if (sym == XKB_KEY_NoSymbol) {
        sym = xkb_keysym_from_name(name, XKB_KEYSYM_NO_FLAGS);
    }
    if (sym == XKB_KEY_NoSymbol) {
        sym = xkb_keysym_from_name(name, XKB_KEYSYM_CASE_INSENSITIVE);
    }

    return sym;
}

static bool resolve_key_name(const char *name, uint32_t *evdev_out, bool *needs_shift_out) {
    return resolve_keysym_to_evdev(lookup_key_sym(name), evdev_out, needs_shift_out);
}

static bool is_shift_keysym(xkb_keysym_t sym) {
    return sym == XKB_KEY_Shift_L || sym == XKB_KEY_Shift_R;
}

static bool is_non_shift_modifier_keysym(xkb_keysym_t sym) {
    switch (sym) {
    case XKB_KEY_Control_L:
    case XKB_KEY_Control_R:
    case XKB_KEY_Alt_L:
    case XKB_KEY_Alt_R:
    case XKB_KEY_Super_L:
    case XKB_KEY_Super_R:
    case XKB_KEY_Meta_L:
    case XKB_KEY_Meta_R:
    case XKB_KEY_Hyper_L:
    case XKB_KEY_Hyper_R:
    case XKB_KEY_ISO_Level3_Shift:
        return true;
    default:
        return false;
    }
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ---------------- Command Handlers ---------------- */

static int cmd_move(int argc, char **argv, char *err, size_t errlen) {
    if (argc != 5) {
        snprintf(err, errlen, "MOVE requires 4 args: x y x_extent y_extent");
        return -1;
    }
    long x = 0, y = 0, xe = 0, ye = 0;
    if (!parse_long_strict(argv[1], &x) || !parse_long_strict(argv[2], &y) ||
        !parse_long_strict(argv[3], &xe) || !parse_long_strict(argv[4], &ye)) {
        snprintf(err, errlen, "invalid integer in MOVE");
        return -1;
    }
    if (xe <= 0 || ye <= 0 || x < 0 || y < 0) {
        snprintf(err, errlen, "MOVE requires x>=0, y>=0, x_extent>0, y_extent>0");
        return -1;
    }
    if (x > xe) x = xe;
    if (y > ye) y = ye;

    zwlr_virtual_pointer_v1_motion_absolute(
        g_vp, now_ms(), (uint32_t)x, (uint32_t)y, (uint32_t)xe, (uint32_t)ye);
    zwlr_virtual_pointer_v1_frame(g_vp);
    return 0;
}

static int cmd_click(int argc, char **argv, char *err, size_t errlen) {
    if (argc < 2 || argc > 3) {
        snprintf(err, errlen, "CLICK requires: <btn> [count]");
        return -1;
    }
    uint32_t btn = 0;
    if (!parse_button(argv[1], &btn)) {
        snprintf(err, errlen, "invalid button: %s", argv[1]);
        return -1;
    }
    long count = 1;
    if (argc == 3) {
        if (!parse_long_strict(argv[2], &count) || count < 1 || count > 3) {
            snprintf(err, errlen, "CLICK count must be 1..3");
            return -1;
        }
    }

    for (long c = 0; c < count; c++) {
        if (g_stop_requested) {
            break;
        }
        if (c > 0) {
            sleep_ms_interruptible(CLICK_GAP_MS);
            if (g_stop_requested) {
                break;
            }
        }
        zwlr_virtual_pointer_v1_button(g_vp, now_ms(), btn, WL_POINTER_BUTTON_STATE_PRESSED);
        zwlr_virtual_pointer_v1_frame(g_vp);
        track_btn_down(btn);
        wl_display_flush(g_display);

        sleep_ms_interruptible(CLICK_HOLD_MS);

        track_btn_up(btn);
        zwlr_virtual_pointer_v1_button(g_vp, now_ms(), btn, WL_POINTER_BUTTON_STATE_RELEASED);
        zwlr_virtual_pointer_v1_frame(g_vp);
        wl_display_flush(g_display);
    }
    return 0;
}

static int cmd_btn_down(int argc, char **argv, char *err, size_t errlen) {
    if (argc != 2) {
        snprintf(err, errlen, "BTN_DOWN requires 1 arg: <btn>");
        return -1;
    }
    uint32_t btn = 0;
    if (!parse_button(argv[1], &btn)) {
        snprintf(err, errlen, "invalid button: %s", argv[1]);
        return -1;
    }
    btn_press_code(btn);
    return 0;
}

static int cmd_btn_up(int argc, char **argv, char *err, size_t errlen) {
    if (argc != 2) {
        snprintf(err, errlen, "BTN_UP requires 1 arg: <btn>");
        return -1;
    }
    uint32_t btn = 0;
    if (!parse_button(argv[1], &btn)) {
        snprintf(err, errlen, "invalid button: %s", argv[1]);
        return -1;
    }
    btn_release_code(btn);
    return 0;
}

static int cmd_scroll(int argc, char **argv, char *err, size_t errlen) {
    if (argc < 3 || argc > 4) {
        snprintf(err, errlen, "SCROLL requires: <axis> <steps> [value120]");
        return -1;
    }
    uint32_t axis = 0;
    if (!parse_axis(argv[1], &axis)) {
        snprintf(err, errlen, "invalid scroll axis: %s", argv[1]);
        return -1;
    }
    long steps = 0;
    if (!parse_long_strict(argv[2], &steps) || steps < INT32_MIN || steps > INT32_MAX) {
        snprintf(err, errlen, "invalid scroll steps: %s", argv[2]);
        return -1;
    }
    long value120 = steps * 120L;
    if (argc == 4) {
        if (!parse_long_strict(argv[3], &value120)) {
            snprintf(err, errlen, "invalid scroll value120: %s", argv[3]);
            return -1;
        }
    }

    if (steps == 0 && value120 == 0) {
        return 0;
    }

    /* 15.0 logical units per standard 120-unit wheel detent */
    double delta = ((double)value120 / 120.0) * 15.0;
    wl_fixed_t fixed_val = wl_fixed_from_double(delta);

    zwlr_virtual_pointer_v1_axis_source(g_vp, WL_POINTER_AXIS_SOURCE_WHEEL);
    if (steps != 0) {
        zwlr_virtual_pointer_v1_axis_discrete(
            g_vp, now_ms(), axis, fixed_val, (int32_t)steps);
    } else {
        zwlr_virtual_pointer_v1_axis(g_vp, now_ms(), axis, fixed_val);
    }
    zwlr_virtual_pointer_v1_frame(g_vp);
    return 0;
}

static int cmd_key_down(int argc, char **argv, char *err, size_t errlen) {
    if (argc != 2) {
        snprintf(err, errlen, "KEY_DOWN requires 1 arg: <key>");
        return -1;
    }
    uint32_t evdev = 0;
    bool needs_shift = false;
    if (!resolve_key_name(argv[1], &evdev, &needs_shift)) {
        snprintf(err, errlen, "unknown key: %s", argv[1]);
        return -1;
    }
    key_press_evdev(evdev);
    return 0;
}

static int cmd_key_up(int argc, char **argv, char *err, size_t errlen) {
    if (argc != 2) {
        snprintf(err, errlen, "KEY_UP requires 1 arg: <key>");
        return -1;
    }
    uint32_t evdev = 0;
    bool needs_shift = false;
    if (!resolve_key_name(argv[1], &evdev, &needs_shift)) {
        snprintf(err, errlen, "unknown key: %s", argv[1]);
        return -1;
    }
    key_release_evdev(evdev);
    return 0;
}

static int cmd_key_tap(int argc, char **argv, char *err, size_t errlen) {
    if (argc < 2) {
        snprintf(err, errlen, "KEY_TAP requires at least 1 key");
        return -1;
    }
    int nkeys = argc - 1;
    if (nkeys > 32) {
        snprintf(err, errlen, "KEY_TAP supports at most 32 keys");
        return -1;
    }

    xkb_keysym_t syms[32];
    bool has_non_shift_mod = false;
    bool has_explicit_shift = false;
    for (int i = 0; i < nkeys; i++) {
        syms[i] = lookup_key_sym(argv[i + 1]);
        if (syms[i] == XKB_KEY_NoSymbol) {
            snprintf(err, errlen, "unknown key: %s", argv[i + 1]);
            return -1;
        }
        if (is_shift_keysym(syms[i])) {
            has_explicit_shift = true;
        } else if (is_non_shift_modifier_keysym(syms[i])) {
            has_non_shift_mod = true;
        }
    }

    uint32_t evdevs[32];
    bool needs_shift[32];
    for (int i = 0; i < nkeys; i++) {
        xkb_keysym_t sym = syms[i];
        /* In a non-Shift modifier chord without explicit Shift (e.g. "ctrl T"),
         * resolve single uppercase ASCII letters to lowercase so we do not inject
         * an unintended Shift_L (turning Ctrl+T into Ctrl+Shift+T). */
        if (has_non_shift_mod && !has_explicit_shift &&
            sym >= XKB_KEY_A && sym <= XKB_KEY_Z) {
            sym = (xkb_keysym_t)(sym - XKB_KEY_A + XKB_KEY_a);
        }
        if (!resolve_keysym_to_evdev(sym, &evdevs[i], &needs_shift[i])) {
            snprintf(err, errlen, "unknown key: %s", argv[i + 1]);
            return -1;
        }
    }

    /* Track only keys newly pressed by this KEY_TAP so we never release caller-held keys. */
    uint32_t pressed[64];
    int npressed = 0;

    for (int i = 0; i < nkeys; i++) {
        if (needs_shift[i] && !is_shift_held()) {
            if (key_press_evdev(g_shift_l_evdev)) {
                pressed[npressed++] = g_shift_l_evdev;
            }
        }
        if (key_press_evdev(evdevs[i])) {
            pressed[npressed++] = evdevs[i];
        }
    }
    wl_display_flush(g_display);

    sleep_ms_interruptible(KEY_TAP_HOLD_MS);

    for (int i = npressed - 1; i >= 0; i--) {
        key_release_evdev(pressed[i]);
    }
    return 0;
}

static int type_ascii_bytes(const uint8_t *bytes, size_t len, char *err, size_t errlen) {
    /* Pre-validate all bytes and resolve every key before emitting any events. */
    uint32_t *evdevs = NULL;
    bool *shifts = NULL;
    if (len > 0) {
        evdevs = malloc(len * sizeof(uint32_t));
        shifts = malloc(len * sizeof(bool));
        if (!evdevs || !shifts) {
            free(evdevs);
            free(shifts);
            snprintf(err, errlen, "out of memory");
            return -1;
        }
    }

    for (size_t i = 0; i < len; i++) {
        uint8_t b = bytes[i];
        if (b >= 0x80) {
            free(evdevs);
            free(shifts);
            snprintf(err, errlen, "non-ascii");
            return -1;
        }
        xkb_keysym_t sym = XKB_KEY_NoSymbol;
        if (b == '\t') {
            sym = XKB_KEY_Tab;
        } else if (b == '\n') {
            sym = XKB_KEY_Return;
        } else if (b >= 0x20 && b <= 0x7e) {
            sym = xkb_utf32_to_keysym((uint32_t)b);
        } else {
            free(evdevs);
            free(shifts);
            snprintf(err, errlen, "non-ascii");
            return -1;
        }
        if (!resolve_keysym_to_evdev(sym, &evdevs[i], &shifts[i])) {
            free(evdevs);
            free(shifts);
            snprintf(err, errlen, "unmapped ascii byte 0x%02x", b);
            return -1;
        }
    }

    for (size_t i = 0; i < len && !g_stop_requested; i++) {
        bool pushed_shift = false;
        if (shifts[i] && !is_shift_held()) {
            pushed_shift = key_press_evdev(g_shift_l_evdev);
        }
        bool pushed_key = key_press_evdev(evdevs[i]);
        wl_display_flush(g_display);

        sleep_ms_interruptible(TYPE_HOLD_MS);

        if (pushed_key) {
            key_release_evdev(evdevs[i]);
        }
        if (pushed_shift) {
            key_release_evdev(g_shift_l_evdev);
        }
        wl_display_flush(g_display);

        if (i + 1 < len && !g_stop_requested) {
            sleep_ms_interruptible(TYPE_GAP_MS);
        }
    }

    free(evdevs);
    free(shifts);
    return 0;
}

static int cmd_type_ascii(int argc, char **argv, char *err, size_t errlen) {
    if (argc != 2) {
        snprintf(err, errlen, "TYPE_ASCII requires 1 arg: <hex>");
        return -1;
    }
    const char *hex = argv[1];
    size_t hexlen = strlen(hex);
    if ((hexlen % 2) != 0) {
        snprintf(err, errlen, "invalid hex length");
        return -1;
    }
    size_t blen = hexlen / 2;
    uint8_t *buf = NULL;
    if (blen > 0) {
        buf = malloc(blen);
        if (!buf) {
            snprintf(err, errlen, "out of memory");
            return -1;
        }
    }
    for (size_t i = 0; i < blen; i++) {
        int hi = hex_nibble(hex[2 * i]);
        int lo = hex_nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            free(buf);
            snprintf(err, errlen, "invalid hex character");
            return -1;
        }
        buf[i] = (uint8_t)((hi << 4) | lo);
    }

    int rc = type_ascii_bytes(buf, blen, err, errlen);
    free(buf);
    return rc;
}

static int cmd_sleep(int argc, char **argv, char *err, size_t errlen) {
    if (argc != 2) {
        snprintf(err, errlen, "SLEEP requires 1 arg: <ms>");
        return -1;
    }
    long ms = 0;
    if (!parse_long_strict(argv[1], &ms) || ms < 0) {
        snprintf(err, errlen, "invalid sleep ms: %s", argv[1]);
        return -1;
    }
    wl_display_flush(g_display);
    sleep_ms_interruptible(ms);
    return 0;
}

static int cmd_release_all(int argc, char **argv, char *err, size_t errlen) {
    (void)argv;
    if (argc != 1) {
        snprintf(err, errlen, "RELEASE_ALL takes no arguments");
        return -1;
    }
    if (release_all_inputs() < 0) {
        snprintf(err, errlen, "wayland display error");
        return -2;
    }
    return 0;
}

static int cmd_ping(int argc, char **argv, char *err, size_t errlen) {
    (void)argv;
    if (argc != 1) {
        snprintf(err, errlen, "PING takes no arguments");
        return -1;
    }
    return 0;
}

/* Returns:
 *   0  -> OK
 *   1  -> QUIT requested (already released inputs)
 *  -1  -> command error (err populated, connection still alive)
 *  -2  -> fatal Wayland display error
 */
static int dispatch_command(int argc, char **argv, char *err, size_t errlen) {
    if (argc == 0) {
        snprintf(err, errlen, "empty command");
        return -1;
    }
    const char *cmd = argv[0];
    int rc = 0;

    if (strcasecmp(cmd, "MOVE") == 0) {
        rc = cmd_move(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "CLICK") == 0) {
        rc = cmd_click(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "BTN_DOWN") == 0 || strcasecmp(cmd, "DOWN") == 0) {
        rc = cmd_btn_down(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "BTN_UP") == 0 || strcasecmp(cmd, "UP") == 0) {
        rc = cmd_btn_up(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "SCROLL") == 0) {
        rc = cmd_scroll(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "KEY_DOWN") == 0) {
        rc = cmd_key_down(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "KEY_UP") == 0) {
        rc = cmd_key_up(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "KEY_TAP") == 0) {
        rc = cmd_key_tap(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "TYPE_ASCII") == 0) {
        rc = cmd_type_ascii(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "SLEEP") == 0) {
        rc = cmd_sleep(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "RELEASE_ALL") == 0) {
        return cmd_release_all(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "PING") == 0) {
        rc = cmd_ping(argc, argv, err, errlen);
    } else if (strcasecmp(cmd, "QUIT") == 0) {
        if (argc != 1) {
            snprintf(err, errlen, "QUIT takes no arguments");
            return -1;
        }
        if (release_all_inputs() < 0) {
            snprintf(err, errlen, "wayland display error");
            return -2;
        }
        return 1;
    } else {
        snprintf(err, errlen, "unknown command: %s", cmd);
        return -1;
    }

    if (rc < 0) {
        return rc;
    }
    if (flush_and_roundtrip() < 0) {
        snprintf(err, errlen, "wayland display error");
        return -2;
    }
    return 0;
}

/* ---------------- Wayland & XKB Lifecycle ---------------- */

static int init_wayland_and_xkb(void) {
    g_display = wl_display_connect(NULL);
    if (!g_display) {
        fprintf(stderr, "hypr-input: cannot connect to Wayland display\n");
        return -1;
    }

    g_registry = wl_display_get_registry(g_display);
    if (!g_registry) {
        fprintf(stderr, "hypr-input: failed to get wl_registry\n");
        return -1;
    }
    wl_registry_add_listener(g_registry, &g_reg_listener, NULL);
    if (wl_display_roundtrip(g_display) < 0) {
        fprintf(stderr, "hypr-input: initial Wayland roundtrip failed\n");
        return -1;
    }

    if (!g_seat) {
        fprintf(stderr, "hypr-input: compositor did not advertise wl_seat\n");
        return -1;
    }
    if (!g_vp_mgr) {
        fprintf(stderr, "hypr-input: compositor does not expose zwlr_virtual_pointer_manager_v1\n");
        return -1;
    }
    if (!g_vk_mgr) {
        fprintf(stderr, "hypr-input: compositor does not expose zwp_virtual_keyboard_manager_v1\n");
        return -1;
    }

    g_vp = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(g_vp_mgr, g_seat);
    if (!g_vp) {
        fprintf(stderr, "hypr-input: create_virtual_pointer failed\n");
        return -1;
    }

    g_vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(g_vk_mgr, g_seat);
    if (!g_vk) {
        fprintf(stderr, "hypr-input: create_virtual_keyboard failed\n");
        return -1;
    }

    g_xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!g_xkb_ctx) {
        fprintf(stderr, "hypr-input: xkb_context_new failed\n");
        return -1;
    }

    struct xkb_rule_names rules = {
        .rules = "evdev",
        .model = "pc104",
        .layout = "us",
        .variant = "",
        .options = "",
    };
    g_xkb_keymap = xkb_keymap_new_from_names(g_xkb_ctx, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!g_xkb_keymap) {
        fprintf(stderr, "hypr-input: failed to compile US XKB keymap\n");
        return -1;
    }

    g_xkb_state = xkb_state_new(g_xkb_keymap);
    if (!g_xkb_state) {
        fprintf(stderr, "hypr-input: xkb_state_new failed\n");
        return -1;
    }

    bool dummy_shift = false;
    (void)resolve_keysym_to_evdev(XKB_KEY_Shift_L, &g_shift_l_evdev, &dummy_shift);
    (void)resolve_keysym_to_evdev(XKB_KEY_Shift_R, &g_shift_r_evdev, &dummy_shift);

    char *keymap_str = xkb_keymap_get_as_string(g_xkb_keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!keymap_str) {
        fprintf(stderr, "hypr-input: xkb_keymap_get_as_string failed\n");
        return -1;
    }
    size_t keymap_size = strlen(keymap_str) + 1; /* Include trailing NUL byte */
    int fd = create_shm_fd(keymap_str, keymap_size);
    free(keymap_str);
    if (fd < 0) {
        fprintf(stderr, "hypr-input: failed to create keymap shm fd: %s\n", strerror(errno));
        return -1;
    }

    zwp_virtual_keyboard_v1_keymap(
        g_vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)keymap_size);
    close(fd);

    sync_modifiers(true);
    if (flush_and_roundtrip() < 0) {
        fprintf(stderr, "hypr-input: Wayland error after uploading keymap\n");
        return -1;
    }

    return 0;
}

static void cleanup_wayland_and_xkb(void) {
    if (g_display && wl_display_get_error(g_display) == 0 && (g_vp || g_vk)) {
        (void)release_all_inputs();
    }

    if (g_xkb_state) {
        xkb_state_unref(g_xkb_state);
        g_xkb_state = NULL;
    }
    if (g_xkb_keymap) {
        xkb_keymap_unref(g_xkb_keymap);
        g_xkb_keymap = NULL;
    }
    if (g_xkb_ctx) {
        xkb_context_unref(g_xkb_ctx);
        g_xkb_ctx = NULL;
    }

    if (g_vk) {
        zwp_virtual_keyboard_v1_destroy(g_vk);
        g_vk = NULL;
    }
    if (g_vp) {
        zwlr_virtual_pointer_v1_destroy(g_vp);
        g_vp = NULL;
    }
    if (g_vk_mgr) {
        zwp_virtual_keyboard_manager_v1_destroy(g_vk_mgr);
        g_vk_mgr = NULL;
    }
    if (g_vp_mgr) {
        zwlr_virtual_pointer_manager_v1_destroy(g_vp_mgr);
        g_vp_mgr = NULL;
    }
    if (g_seat) {
        wl_seat_destroy(g_seat);
        g_seat = NULL;
    }
    if (g_registry) {
        wl_registry_destroy(g_registry);
        g_registry = NULL;
    }
    if (g_display) {
        wl_display_disconnect(g_display);
        g_display = NULL;
    }
}

/* ---------------- Daemon Mode ---------------- */

static int tokenize_line(char *line, char **tokens, int max_tokens) {
    int count = 0;
    char *p = line;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        if (count >= max_tokens) {
            return -1;
        }
        tokens[count++] = p;
        while (*p && !isspace((unsigned char)*p)) {
            p++;
        }
        if (*p) {
            *p++ = '\0';
        }
    }
    return count;
}

#define STDIN_INITIAL_CAP 4096U
#define STDIN_MAX_LINE_LEN (16U * 1024U * 1024U)

typedef struct {
    char *buf;
    size_t pos;
    size_t len;
    size_t cap;
    bool eof;
} StdinReader;

static void stdin_reader_free(StdinReader *r) {
    free(r->buf);
    r->buf = NULL;
    r->pos = 0;
    r->len = 0;
    r->cap = 0;
    r->eof = false;
}

/* Reads the next newline-delimited line from STDIN_FILENO while multiplexing
 * the self-pipe g_sig_pipe[0] via poll() so SIGTERM/SIGINT can never hit a
 * lost-wakeup race before blocking on stdin.
 *
 * Returns:
 *   1 -> line available in *line_out (NUL-terminated, trailing CR/LF stripped)
 *   0 -> EOF or stop signal requested
 *  -1 -> I/O, line-length, or allocation error
 */
static int stdin_reader_read_line(StdinReader *r, char **line_out) {
    for (;;) {
        if (g_stop_requested) {
            return 0;
        }

        size_t avail = r->len - r->pos;
        if (avail > 0) {
            char *nl = memchr(r->buf + r->pos, '\n', avail);
            if (nl) {
                char *line = r->buf + r->pos;
                size_t line_len = (size_t)(nl - line);
                line[line_len] = '\0';
                while (line_len > 0 && line[line_len - 1] == '\r') {
                    line[--line_len] = '\0';
                }
                r->pos = (size_t)(nl - r->buf) + 1;
                if (r->pos == r->len) {
                    r->pos = 0;
                    r->len = 0;
                }
                *line_out = line;
                return 1;
            }
        }

        if (r->eof) {
            if (avail > 0) {
                char *line = r->buf + r->pos;
                size_t line_len = avail;
                line[line_len] = '\0';
                while (line_len > 0 && line[line_len - 1] == '\r') {
                    line[--line_len] = '\0';
                }
                r->pos = 0;
                r->len = 0;
                *line_out = line;
                return 1;
            }
            return 0;
        }

        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = STDIN_FILENO;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (g_sig_pipe[0] >= 0) {
            pfds[1].fd = g_sig_pipe[0];
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }

        int pr = poll(pfds, nfds, -1);
        if (g_stop_requested) {
            return 0;
        }
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
            return 0;
        }
        if (pfds[0].revents & POLLNVAL) {
            r->eof = true;
            continue;
        }
        if (!(pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            continue;
        }

        /* Compact unread bytes to the front before reading more. */
        if (r->pos > 0) {
            if (avail > 0) {
                memmove(r->buf, r->buf + r->pos, avail);
            }
            r->len = avail;
            r->pos = 0;
        }

        if (r->len >= STDIN_MAX_LINE_LEN) {
            return -1;
        }

        if (r->cap == 0 || (r->cap - r->len - 1) < 1024U) {
            size_t new_cap = r->cap ? r->cap * 2 : STDIN_INITIAL_CAP + 1;
            if (new_cap < r->len + STDIN_INITIAL_CAP + 1) {
                new_cap = r->len + STDIN_INITIAL_CAP + 1;
            }
            if (new_cap > STDIN_MAX_LINE_LEN + 1) {
                new_cap = STDIN_MAX_LINE_LEN + 1;
            }
            if (new_cap > r->cap) {
                char *grown = realloc(r->buf, new_cap);
                if (!grown) {
                    return -1;
                }
                r->buf = grown;
                r->cap = new_cap;
            }
        }

        size_t space = r->cap - r->len - 1;
        ssize_t n = read(STDIN_FILENO, r->buf + r->len, space);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            r->eof = true;
            continue;
        }
        r->len += (size_t)n;
    }
}

static int run_daemon(void) {
    fputs("READY\n", stdout);
    fflush(stdout);

    StdinReader reader = {0};
    int exit_code = 0;

    while (!g_stop_requested) {
        char *line = NULL;
        int r = stdin_reader_read_line(&reader, &line);
        if (r == 0) {
            /* EOF or signal interruption */
            break;
        }
        if (r < 0) {
            exit_code = 1;
            break;
        }

        char *tokens[MAX_CMD_TOKENS];
        int ntok = tokenize_line(line, tokens, MAX_CMD_TOKENS);
        if (ntok < 0) {
            fputs("ERR too many arguments\n", stdout);
            fflush(stdout);
            continue;
        }

        char err[256] = {0};
        int rc = dispatch_command(ntok, tokens, err, sizeof(err));
        if (rc == 0) {
            fputs("OK\n", stdout);
            fflush(stdout);
        } else if (rc == 1) {
            fputs("OK\n", stdout);
            fflush(stdout);
            exit_code = 0;
            break;
        } else if (rc == -2) {
            fprintf(stdout, "ERR %s\n", err[0] ? err : "wayland display error");
            fflush(stdout);
            exit_code = 1;
            break;
        } else {
            fprintf(stdout, "ERR %s\n", err[0] ? err : "command failed");
            fflush(stdout);
        }
    }

    stdin_reader_free(&reader);
    return exit_code;
}

/* ---------------- One-Shot CLI Mode ---------------- */

static void print_usage(FILE *out) {
    fputs(
        "Usage:\n"
        "  hypr-input --daemon\n"
        "  hypr-input <cmd> [args...] [<cmd> [args...] ...]\n"
        "\n"
        "Commands (daemon uppercase; CLI case-insensitive):\n"
        "  MOVE <x> <y> <x_extent> <y_extent>\n"
        "  CLICK <btn> [count]\n"
        "  BTN_DOWN <btn>   (CLI alias: down)\n"
        "  BTN_UP <btn>     (CLI alias: up)\n"
        "  SCROLL <axis> <steps> [value120]\n"
        "  KEY_DOWN <key>\n"
        "  KEY_UP <key>\n"
        "  KEY_TAP <k1> [k2 ...] [--]\n"
        "  TYPE_ASCII <hex>\n"
        "  TYPE <text>      (CLI convenience for plain ASCII)\n"
        "  SLEEP <ms>\n"
        "  RELEASE_ALL\n"
        "  PING\n"
        "  QUIT             (daemon only)\n",
        out);
}

static int dispatch_oneshot_cmd(int cmdc, char **cmdv) {
    char err[256] = {0};
    int rc = dispatch_command(cmdc, cmdv, err, sizeof(err));
    if (rc < 0) {
        fprintf(stderr, "hypr-input: %s\n", err);
        return rc == -2 ? 1 : 2;
    }
    return 0;
}

static int run_oneshot(int argc, char **argv) {
    int i = 1;
    while (i < argc && !g_stop_requested) {
        const char *op = argv[i];
        int nargs = 0;
        int advance = 0;

        if (strcasecmp(op, "MOVE") == 0) {
            if (i + 4 >= argc) {
                fprintf(stderr, "hypr-input: MOVE requires 4 args\n");
                return 2;
            }
            nargs = 5;
        } else if (strcasecmp(op, "CLICK") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "hypr-input: CLICK requires <btn> [count]\n");
                return 2;
            }
            long maybe_count = 0;
            nargs = (i + 2 < argc && parse_long_strict(argv[i + 2], &maybe_count) &&
                     maybe_count >= 1 && maybe_count <= 3) ? 3 : 2;
        } else if (strcasecmp(op, "BTN_DOWN") == 0 || strcasecmp(op, "DOWN") == 0 ||
                   strcasecmp(op, "BTN_UP") == 0 || strcasecmp(op, "UP") == 0 ||
                   strcasecmp(op, "KEY_DOWN") == 0 || strcasecmp(op, "KEY_UP") == 0 ||
                   strcasecmp(op, "TYPE_ASCII") == 0 || strcasecmp(op, "SLEEP") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "hypr-input: %s requires 1 arg\n", op);
                return 2;
            }
            nargs = 2;
        } else if (strcasecmp(op, "TYPE") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "hypr-input: TYPE requires 1 arg\n");
                return 2;
            }
            char err[256] = {0};
            const char *txt = argv[i + 1];
            if (type_ascii_bytes((const uint8_t *)txt, strlen(txt), err, sizeof(err)) < 0) {
                fprintf(stderr, "hypr-input: %s\n", err);
                return 2;
            }
            if (flush_and_roundtrip() < 0) {
                fprintf(stderr, "hypr-input: wayland display error\n");
                return 1;
            }
            i += 2;
            continue;
        } else if (strcasecmp(op, "SCROLL") == 0) {
            if (i + 2 >= argc) {
                fprintf(stderr, "hypr-input: SCROLL requires <axis> <steps> [value120]\n");
                return 2;
            }
            long maybe_v120 = 0;
            nargs = (i + 3 < argc && parse_long_strict(argv[i + 3], &maybe_v120)) ? 4 : 3;
        } else if (strcasecmp(op, "KEY_TAP") == 0) {
            int j = i + 1;
            while (j < argc && strcmp(argv[j], "--") != 0) {
                if (j - i >= 33) {
                    fprintf(stderr, "hypr-input: KEY_TAP supports at most 32 keys\n");
                    return 2;
                }
                j++;
            }
            nargs = j - i;
            if (nargs < 2) {
                fprintf(stderr, "hypr-input: KEY_TAP requires at least 1 key\n");
                return 2;
            }
            advance = (j < argc && strcmp(argv[j], "--") == 0) ? (nargs + 1) : nargs;
        } else if (strcasecmp(op, "RELEASE_ALL") == 0 || strcasecmp(op, "PING") == 0) {
            nargs = 1;
        } else {
            fprintf(stderr, "hypr-input: unknown command: %s\n", op);
            return 2;
        }

        int rc = dispatch_oneshot_cmd(nargs, &argv[i]);
        if (rc != 0) {
            return rc;
        }
        i += (advance > 0) ? advance : nargs;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(stderr);
        return 2;
    }
    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        print_usage(stdout);
        return 0;
    }

    bool daemon_mode = false;
    if (strcmp(argv[1], "--daemon") == 0) {
        if (argc != 2) {
            fprintf(stderr, "hypr-input: --daemon takes no extra arguments\n");
            return 2;
        }
        daemon_mode = true;
    }

    if (install_signal_handlers() < 0) {
        return 1;
    }

    if (init_wayland_and_xkb() < 0) {
        cleanup_wayland_and_xkb();
        cleanup_signal_pipe();
        return 1;
    }

    int rc = daemon_mode ? run_daemon() : run_oneshot(argc, argv);
    cleanup_wayland_and_xkb();
    cleanup_signal_pipe();
    return rc;
}
