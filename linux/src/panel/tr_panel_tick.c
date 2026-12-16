/* Per-iteration UI housekeeping shared by the Wayland and X11 panel loops:
 * expire transient feedback, harvest async workers, kick peer discovery. */
#include "tr_panel_internal.h"

#include <stdio.h>

void tr_panel_tick(tr_wl_panel_t *p, int64_t now, bool *any_active_timer, bool *any_clip_pending) {
    *any_active_timer = false;
    *any_clip_pending = false;

    /* Expire copied / toast / peer transient feedback cleanly */
    if (p->state.copied_until_ms > 0) {
        if (now >= p->state.copied_until_ms) {
            p->state.copied_until_ms = 0;
            p->dirty = true;
        } else {
            *any_active_timer = true;
        }
    }
    if (p->state.direct_copied_until_ms > 0) {
        if (now >= p->state.direct_copied_until_ms) {
            p->state.direct_copied_until_ms = 0;
            p->dirty = true;
        } else {
            *any_active_timer = true;
        }
    }
    if (p->state.toast_until_ms > 0) {
        if (now >= p->state.toast_until_ms) {
            p->state.toast_until_ms = 0;
            p->state.toast_text[0] = '\0';
            p->dirty = true;
        } else {
            *any_active_timer = true;
        }
    }
    for (size_t i = 0; i < p->state.peer_count; ++i) {
        tr_panel_peer_t *peer = &p->state.peers[i];
        if (peer->connecting_until_ms > 0) {
            if (now >= peer->connecting_until_ms) {
                peer->connecting_until_ms = 0;
                p->dirty = true;
            } else {
                *any_active_timer = true;
            }
        }
        if (peer->waking_until_ms > 0) {
            if (now >= peer->waking_until_ms) {
                peer->waking_until_ms = 0;
                snprintf(peer->wake_feedback, sizeof(peer->wake_feedback), "%s",
                         peer->pending_wake_feedback[0] ? peer->pending_wake_feedback : "Wake signal sent");
                peer->wake_feedback_is_err = peer->pending_wake_is_err;
                peer->wake_feedback_until_ms = now + 4000;
                p->dirty = true;
                *any_active_timer = true;
            } else {
                *any_active_timer = true;
            }
        }
        if (peer->copied_until_ms > 0) {
            if (now >= peer->copied_until_ms) {
                peer->copied_until_ms = 0;
                p->dirty = true;
            } else {
                *any_active_timer = true;
            }
        }
        if (peer->wake_feedback_until_ms > 0) {
            if (now >= peer->wake_feedback_until_ms) {
                peer->wake_feedback_until_ms = 0;
                peer->wake_feedback[0] = '\0';
                p->dirty = true;
            } else {
                *any_active_timer = true;
            }
        }
    }

    /* Harvest async clipboard copy & Wake-on-LAN results (non-blocking) */
    tr_panel_poll_pending_clips(p, now, any_clip_pending);
    tr_panel_poll_wake_result(p, now);
    tr_panel_poll_update_result(p);

    /* Harvest async peer probe results & kick periodic discovery */
    tr_panel_poll_peer_probe_result(p);
    if (p->cfg.fuzz_steps == 0 && p->configured && !p->probe_thread_active &&
        p->next_probe_ms > 0 && now >= p->next_probe_ms) {
        tr_panel_start_peer_probe_async(p);
    }
}
