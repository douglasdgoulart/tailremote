#include "tr_input_keymap.h"
#include "tr_input_wayland_internal.h"
#include "input/tr_dom_keycode.h"

bool tr_input_key_bitset_get(const uint64_t bits[4], uint32_t keycode) {
    if (keycode >= 256) {
        return false;
    }
    return (bits[keycode >> 6] & (1ULL << (keycode & 63u))) != 0;
}

void tr_input_key_bitset_set(uint64_t bits[4], uint32_t keycode, bool down) {
    if (keycode >= 256) {
        return;
    }
    uint64_t mask = 1ULL << (keycode & 63u);
    if (down) {
        bits[keycode >> 6] |= mask;
    } else {
        bits[keycode >> 6] &= ~mask;
    }
}

static bool is_modifier_keycode(uint32_t keycode) {
    return keycode == TR_KEY_LEFTSHIFT || keycode == TR_KEY_RIGHTSHIFT ||
           keycode == TR_KEY_LEFTCTRL  || keycode == TR_KEY_RIGHTCTRL  ||
           keycode == TR_KEY_LEFTALT   || keycode == TR_KEY_RIGHTALT   ||
           keycode == TR_KEY_LEFTMETA  || keycode == TR_KEY_RIGHTMETA;
}

static uint32_t compute_mods_depressed(const struct tr_input *in, uint8_t hint_mods,
                                       uint32_t event_keycode, bool down) {
    uint32_t m = 0;
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTSHIFT) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTSHIFT)) {
        m |= TR_XKB_MOD_SHIFT;
    }
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTCTRL) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTCTRL)) {
        m |= TR_XKB_MOD_CTRL;
    }
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTALT) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTALT)) {
        m |= TR_XKB_MOD_MOD1;
    }
    if (tr_input_key_bitset_get(in->pressed_keys, TR_KEY_LEFTMETA) ||
        tr_input_key_bitset_get(in->pressed_keys, TR_KEY_RIGHTMETA)) {
        m |= TR_XKB_MOD_MOD4;
    }

    /* Merge browser modifier hints for non-modifier key events */
    if (!is_modifier_keycode(event_keycode) || down) {
        if (hint_mods & TR_MOD_SHIFT) m |= TR_XKB_MOD_SHIFT;
        if (hint_mods & TR_MOD_CTRL)  m |= TR_XKB_MOD_CTRL;
        if (hint_mods & TR_MOD_ALT)   m |= TR_XKB_MOD_MOD1;
        if (hint_mods & TR_MOD_META)  m |= TR_XKB_MOD_MOD4;
    }
    return m;
}

static void keyboard_handle_keymap(void *data, struct wl_keyboard *kbd,
                                   uint32_t format, int32_t fd, uint32_t size) {
    (void)kbd;
    struct tr_input *in = (struct tr_input *)data;
    if (fd < 0) {
        return;
    }
    if (!in || format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 ||
        size == 0u || size > TR_XKB_MAX_KEYMAP_BYTES) {
        close(fd);
        return;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)size) {
        close(fd);
        return;
    }

    void *mapped = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        return;
    }

    const int rc = tr_xkb_load_keymap(&in->xkb, (const char *)mapped, size, in->pressed_keys);
    munmap(mapped, size);
    if (rc > 0) {
        in->keymap_dirty = true;
        in->active_group = in->xkb.active_group;
    }
}

static void keyboard_handle_enter(void *data, struct wl_keyboard *kbd, uint32_t serial,
                                  struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)kbd; (void)serial; (void)surface; (void)keys;
}

static void keyboard_handle_leave(void *data, struct wl_keyboard *kbd, uint32_t serial,
                                  struct wl_surface *surface) {
    (void)data; (void)kbd; (void)serial; (void)surface;
}

static void keyboard_handle_key(void *data, struct wl_keyboard *kbd, uint32_t serial,
                                uint32_t time, uint32_t key, uint32_t state) {
    (void)data; (void)kbd; (void)serial; (void)time; (void)key; (void)state;
}

static void keyboard_handle_modifiers(void *data, struct wl_keyboard *kbd, uint32_t serial,
                                      uint32_t mods_depressed, uint32_t mods_latched,
                                      uint32_t mods_locked, uint32_t group) {
    (void)kbd; (void)serial; (void)mods_depressed; (void)mods_latched; (void)mods_locked;
    struct tr_input *in = (struct tr_input *)data;
    if (!in) {
        return;
    }
    if (tr_xkb_set_group(&in->xkb, group, in->pressed_keys)) {
        in->active_group = in->xkb.active_group;
        in->mods_dirty = true;
    }
}

static void keyboard_handle_repeat_info(void *data, struct wl_keyboard *kbd,
                                        int32_t rate, int32_t delay) {
    (void)data; (void)kbd; (void)rate; (void)delay;
}

const struct wl_keyboard_listener tr_input_keyboard_listener = {
    .keymap      = keyboard_handle_keymap,
    .enter       = keyboard_handle_enter,
    .leave       = keyboard_handle_leave,
    .key         = keyboard_handle_key,
    .modifiers   = keyboard_handle_modifiers,
    .repeat_info = keyboard_handle_repeat_info,
};

void tr_input_ensure_default_keymap(struct tr_input *in) {
    if (!in || in->xkb.keymap_str) {
        return;
    }
    (void)tr_xkb_load_keymap(&in->xkb, k_us_evdev_keymap, sizeof(k_us_evdev_keymap), NULL);
    in->active_group = in->xkb.active_group;
}

void tr_input_push_modifiers_locked(struct tr_input *in, uint32_t dep, uint32_t lat,
                                    uint32_t lock, uint32_t grp, bool force) {
    if (!in || !in->vkbd) {
        return;
    }
    if (force || dep != in->mods_depressed || lat != in->mods_latched ||
        lock != in->mods_locked || grp != in->active_group) {
        in->mods_depressed = dep;
        in->mods_latched = lat;
        in->mods_locked = lock;
        in->active_group = grp;
        zwp_virtual_keyboard_v1_modifiers(in->vkbd, dep, lat, lock, grp);
    }
}

int tr_input_upload_xkb_keymap(struct tr_input *in) {
    if (!in || !in->vkbd) {
        return -1;
    }
    const char *src = in->xkb.keymap_str ? in->xkb.keymap_str : k_us_evdev_keymap;
    const size_t size = in->xkb.keymap_str
        ? (in->xkb.keymap_len + 1u)
        : sizeof(k_us_evdev_keymap); /* includes trailing NUL */

    int fd = memfd_create("tailremote-xkb-keymap", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }

    const char *p = src;
    size_t remaining = size;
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

    zwp_virtual_keyboard_v1_keymap(in->vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                   fd, (uint32_t)size);
    close(fd);
    tr_xkb_mark_uploaded(&in->xkb);
    return 0;
}

void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    if (!in || !dom_code) {
        return;
    }

    const uint32_t keycode = tr_dom_code_to_evdev(dom_code);
    if (keycode == 0) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    tr_input_sync_events_locked(in, false, true);
    if (in->vkbd && in->display) {
        const uint32_t ts = tr_input_now_ms();
        const bool was_down = tr_input_key_bitset_get(in->pressed_keys, keycode);
        tr_input_key_bitset_set(in->pressed_keys, keycode, down);
        const bool is_mod = is_modifier_keycode(keycode);

        if (in->xkb.state) {
            uint32_t dep = 0u, lat = 0u, lock = 0u, grp = 0u;
            if (!is_mod) {
                tr_xkb_serialize(&in->xkb, in->pressed_keys, mods, true,
                                 &dep, &lat, &lock, &grp);
                tr_input_push_modifiers_locked(in, dep, lat, lock, grp, false);
            }

            zwp_virtual_keyboard_v1_key(
                in->vkbd,
                ts,
                keycode,
                down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);

            if (down != was_down) {
                tr_xkb_update_key(&in->xkb, keycode, down);
            }

            tr_xkb_serialize(&in->xkb, in->pressed_keys, mods, !is_mod || down,
                             &dep, &lat, &lock, &grp);
            tr_input_push_modifiers_locked(in, dep, lat, lock, grp, false);
        } else {
            if (down && !was_down && keycode == TR_KEY_CAPSLOCK) {
                in->mods_locked ^= TR_XKB_MOD_LOCK;
            } else if (down && !was_down && keycode == TR_KEY_NUMLOCK) {
                in->mods_locked ^= TR_XKB_MOD_MOD2;
            }

            const uint32_t new_depressed = compute_mods_depressed(in, mods, keycode, down);
            if (!is_mod && new_depressed != in->mods_depressed) {
                tr_input_push_modifiers_locked(in, new_depressed, 0u,
                                               in->mods_locked, in->active_group, false);
            }

            zwp_virtual_keyboard_v1_key(
                in->vkbd,
                ts,
                keycode,
                down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);

            if (is_mod || keycode == TR_KEY_CAPSLOCK || keycode == TR_KEY_NUMLOCK) {
                tr_input_push_modifiers_locked(in, new_depressed, 0u,
                                               in->mods_locked, in->active_group, true);
            }
        }

        wl_display_flush(in->display);
    }
    pthread_mutex_unlock(&in->lock);
}

