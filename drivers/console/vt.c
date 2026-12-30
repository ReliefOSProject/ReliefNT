#include "internal.h"
#include <linux/workqueue.h>

/**
 * @brief Save the graphical framebuffer before a text VT paints over it.
 */
static void console_save_graphic_frame(void);

/**
 * @brief Restore the saved graphical framebuffer after returning from text.
 * @return True when a saved frame was restored.
 */
static bool console_restore_graphic_frame(uint32_t number);

static uint8_t *console_graphic_saved;
static size_t console_graphic_saved_bytes;
static uint32_t console_graphic_saved_vt;
static uint64_t last_scroll_present_tick;
static bool scroll_present_queued;

struct console_vt_surface {
    struct framebuffer frame;
    struct fb_console_state state;
    bool initialized;
};

static struct console_vt_surface console_vt_surfaces[CONSOLE_VT_COUNT][2];
uint32_t fb_console_render_vt;
bool fb_console_replaying;

/**
 * @brief Retain a lazily allocated text surface matching the current display.
 * @param number Valid one-based virtual terminal number.
 * @return Its surface, or NULL when allocation or display format is unavailable.
 */
static struct console_vt_surface *fb_console_vt_surface(uint32_t number)
{
    struct console_vt_surface *surface =
        &console_vt_surfaces[number - 1u][vt_text[number - 1u].alternate];
    const struct framebuffer *active = framebuffer_get();
    if (!active->available || !active->pixels) return NULL;
    if (surface->frame.pixels && surface->frame.width == active->width &&
        surface->frame.height == active->height && surface->frame.pitch == active->pitch &&
        surface->frame.bpp == active->bpp &&
        surface->frame.red_field_position == active->red_field_position &&
        surface->frame.red_mask_size == active->red_mask_size &&
        surface->frame.green_field_position == active->green_field_position &&
        surface->frame.green_mask_size == active->green_mask_size &&
        surface->frame.blue_field_position == active->blue_field_position &&
        surface->frame.blue_mask_size == active->blue_mask_size)
        return surface;
    if (surface->frame.pixels) kernel_free(surface->frame.pixels);
    *surface = (struct console_vt_surface){0};
    if (!fb_console_allocate_surface(&surface->frame, active)) return NULL;
    return surface;
}

/** @brief Retain both pixel pages and their cursor/rendition state, including
 * when an application writes while its VT is hidden. Allocation failure leaves
 * the current screen intact. The ANSI parser belongs to the terminal stream.
 */
void fb_console_alternate(bool on, bool clear, bool save_cursor)
{
    uint32_t number = fb_console_render_vt ? fb_console_render_vt : console_active_vt;
    if (!number || number > CONSOLE_VT_COUNT) return;
    struct console_vt_text *t = &vt_text[number - 1];
    if (t->alternate == on) return;
    struct console_vt_surface *old = fb_console_vt_surface(number);
    t->alternate = on;
    struct console_vt_surface *next = fb_console_vt_surface(number);
    t->alternate = !on;
    if (!old || !next) return;
    if (save_cursor && on) fb_console_save_cursor();
    struct fb_console_state stream;
    fb_console_state_save(&stream);
    fb_console_copy_surface(&old->frame, fb_console_framebuffer());
    old->state = stream;
    old->initialized = true;
    t->alternate = on;
    bool staging = fb_console_render_target != NULL;
    if (staging) fb_console_render_target = &next->frame;
    if (next->initialized && !(on && clear)) {
        fb_console_page_restore(&next->state);
        fb_console_copy_surface(fb_console_framebuffer(), &next->frame);
    } else {
        t->charset[0] = t->charset[1] = t->charset_bank = 0;
        fb_console_initialize_fullscreen();
    }
    if (save_cursor && !on) fb_console_restore_cursor();
    __builtin_memcpy(fb_modes.tabs, stream.modes.tabs, sizeof(fb_modes.tabs));
    fb_modes.last = stream.modes.last;
    fb_console_stream_restore(&stream);
    fb_console_state_save(&next->state);
    next->initialized = true;
    if (!staging) {
        const struct framebuffer *active = framebuffer_get();
        fb_console_mark_damage(0, 0, active->width, active->height);
    }
}

void fb_console_reset_alternate(void)
{
    uint32_t number = fb_console_render_vt ? fb_console_render_vt : console_active_vt;
    if (number && number <= CONSOLE_VT_COUNT)
        console_vt_surfaces[number - 1][1].initialized = false;
}

/**
 * @brief Save the visible text pixels and parser before another VT takes over.
 * The caller has removed the software cursor and serializes console access.
 */
static void fb_console_save_active_text(void)
{
    if (!console_active_vt || console_vt_graphical || !fb_console_enabled) return;
    struct console_vt_surface *surface = fb_console_vt_surface(console_active_vt);
    if (!surface) return;
    fb_console_copy_surface(&surface->frame, fb_console_framebuffer());
    fb_console_state_save(&surface->state);
    surface->initialized = true;
}

/** @brief Reconstruct a resized/uncached terminal from its primary page.
 * Queries in retained output have already been answered; only new bytes may
 * generate replies. A fragmented query may still complete after the replay.
 */
static void fb_console_replay_terminal(uint32_t number)
{
    struct console_vt_text *history = &vt_text[number - 1];
    history->alternate = history->application_cursor = history->cursor_hidden = false;
    history->charset[0] = history->charset[1] = history->charset_bank = 0;
    struct console_vt_surface *surface = fb_console_vt_surface(number);
    if (surface) fb_console_render_target = &surface->frame;
    console_utf8 = (struct reliefos_utf8_stream){0};
    fb_console_initialize_fullscreen();
    bool previous = fb_console_replaying;
    fb_console_replaying = true;
    for (size_t i = 0; i < history->length; ++i) fb_console_ansi_feed(history->bytes[i]);
    fb_console_replaying = previous;
}

/**
 * @brief Apply background output to its own retained pixels and streaming parser.
 * @param number Valid one-based destination VT number, currently off screen.
 * @param bytes Output bytes already accepted by the terminal.
 * @param length Number of bytes. Caller serializes console access.
 */
static void fb_console_write_background(uint32_t number, const char *bytes, size_t length)
{
    struct console_vt_surface *surface = fb_console_vt_surface(number);
    if (!surface) return;
    struct fb_console_state previous;
    fb_console_state_save(&previous);
    const struct framebuffer *previous_target = fb_console_render_target;
    uint32_t previous_vt = fb_console_render_vt;
    bool previous_enabled = fb_console_enabled;
    fb_console_render_target = &surface->frame;
    fb_console_render_vt = number;
    fb_console_enabled = true;
    if (surface->initialized) fb_console_state_restore(&surface->state);
    else fb_console_replay_terminal(number);
    for (size_t i = 0; i < length; ++i) fb_console_ansi_feed(bytes[i]);
    surface = fb_console_vt_surface(number);
    if (!surface) {
        fb_console_render_target = previous_target;
        fb_console_render_vt = previous_vt;
        fb_console_enabled = previous_enabled;
        fb_console_state_restore(&previous);
        return;
    }
    fb_console_state_save(&surface->state);
    surface->initialized = true;
    fb_console_render_target = previous_target;
    fb_console_render_vt = previous_vt;
    fb_console_enabled = previous_enabled;
    fb_console_state_restore(&previous);
}

/**
 * @brief Allocate visible or staged text pixels in ordinary RAM.
 * @param frame Receives the layout and allocation.
 * @param display Live framebuffer layout without ownership transfer.
 * @return True when allocation succeeds and the caller can paint the surface.
 */
bool fb_console_allocate_surface(struct framebuffer *frame, const struct framebuffer *display)
{
    uint64_t visible_row_bytes;
    uint64_t allocation_bytes;

    if (!display->available || !display->pixels || !display->width ||
        !display->height || (display->bytes_per_pixel != 3u && display->bytes_per_pixel != 4u))
        return false;
    visible_row_bytes = (uint64_t)display->width * display->bytes_per_pixel;
    allocation_bytes = (uint64_t)display->pitch * display->height;
    if (display->pitch < visible_row_bytes || allocation_bytes > SIZE_MAX)
        return false;
    uint32_t *pixels = kernel_malloc((size_t)allocation_bytes);
    if (!pixels) return false;
    *frame = *display;
    frame->pixels = pixels;
    return true;
}

/**
 * @brief Save the graphical framebuffer before a text VT paints over it.
 */
static void console_save_graphic_frame(void)
{
    const struct framebuffer *fb = framebuffer_get();
    uint64_t bytes64;
    size_t bytes;

    if (!fb->available || !fb->pixels || !fb->pitch || !fb->height) return;
    bytes64 = (uint64_t)fb->pitch * fb->height;
    if (bytes64 > (uint64_t)(size_t)-1) return;
    bytes = (size_t)bytes64;
    if (console_graphic_saved_bytes != bytes) {
        if (console_graphic_saved) kernel_free(console_graphic_saved);
        console_graphic_saved = kernel_malloc(bytes);
        console_graphic_saved_bytes = console_graphic_saved ? bytes : 0;
        console_graphic_saved_vt = 0;
    }
    if (console_graphic_saved) {
        __builtin_memcpy(console_graphic_saved, fb->pixels, bytes);
        console_graphic_saved_vt = console_active_vt;
    }
}

/**
 * @brief Restore the saved graphical framebuffer after returning from text.
 * @return True when a saved frame was restored.
 */
static bool console_restore_graphic_frame(uint32_t number)
{
    const struct framebuffer *fb = framebuffer_get();
    uint64_t bytes64;

    if (!fb->available || !fb->pixels || !fb->pitch || !fb->height) return false;
    bytes64 = (uint64_t)fb->pitch * fb->height;
    if (!console_graphic_saved || console_graphic_saved_vt != number ||
        bytes64 != console_graphic_saved_bytes) return false;
    __builtin_memcpy(fb->pixels, console_graphic_saved, console_graphic_saved_bytes);
    framebuffer_present();
    return true;
}

/** @brief Retain incoming output in batches, trimming old complete lines.
 * @param screen Owning VT history. @param bytes Borrowed output. @param length Byte count.
 * Caller holds TTY execution ownership.
 */
static void fb_console_store_output(struct console_vt_text *screen, const char *bytes, size_t length)
{
    if (!screen->bytes) {
        screen->bytes = kernel_malloc(CONSOLE_VT_TEXT_CAP);
        if (!screen->bytes) return;
    }
    while (length) {
        if (screen->length == CONSOLE_VT_TEXT_CAP) {
            size_t drop = 4096u;
            while (drop < screen->length && screen->bytes[drop - 1u] != '\n') ++drop;
            screen->length -= drop;
            __builtin_memmove(screen->bytes, screen->bytes + drop, screen->length);
        }
        size_t available = CONSOLE_VT_TEXT_CAP - screen->length;
        size_t chunk = length < available ? length : available;
        __builtin_memcpy(screen->bytes + screen->length, bytes, chunk);
        screen->length += chunk;
        length -= chunk;
        bytes += chunk;
    }
}

/** @brief Check display ownership under the TTY execution transaction.
 * @param number One-based VT. @return True when its text is visible.
 */
static bool console_vt_visible(uint32_t number)
{
    return number && number <= CONSOLE_VT_COUNT && number == console_active_vt &&
        !console_vt_graphical;
}

/** @brief Present accumulated scroll damage under workqueue execution ownership.
 * @param work Permanent display work.
 */
static void console_vt_present_scroll(struct work_struct *work)
{
    (void)work;
    scroll_present_queued = false;
    if (console_vt_visible(console_active_vt) && fb_console_scroll_pending()) {
        last_scroll_present_tick = time_ticks();
        console_present();
    }
}

static DECLARE_DELAYED_WORK(scroll_present_work, console_vt_present_scroll);

/**
 * @brief Append terminal output and render it without publishing the screen.
 * @param number Virtual terminal from one through six.
 * @param s Bytes to append; need not be NUL terminated.
 * @param len Number of bytes to append.
 */
void console_vt_append(uint32_t number, const char *s, size_t len)
{
    if (!s || !len || number < 1u || number > CONSOLE_VT_COUNT) return;
    if (console_vga_text_mode) { vga_console_write(number,s,len); return; }
    bool visible = console_vt_visible(number);
    if (visible) fb_console_hide_tty_cursor();
    else fb_console_write_background(number, s, len);
    fb_console_store_output(&vt_text[number - 1u], s, len);
    if (visible)
        for (size_t i = 0; i < len; ++i) fb_console_ansi_feed(s[i]);
}

void console_vt_flush(uint32_t number)
{
    if (!console_vt_visible(number)) return;
    if (!console_vga_text_mode && fb_console_scroll_pending()) {
        uint64_t tick = time_ticks();
        /* Plain text and cursor updates retain immediate presentation. For
         * repeated scrolls, bound framebuffer writes to one per clock tick. */
        if (tick && tick == last_scroll_present_tick) {
            if (!scroll_present_queued)
                scroll_present_queued = schedule_delayed_work(&scroll_present_work, 1);
            if (scroll_present_queued) return;
        }
        last_scroll_present_tick = tick;
    }
    console_present();
}

void console_vt_write(uint32_t number, const char *s, size_t len)
{
    if (!s) return;
    console_vt_append(number, s, len);
    if (console_vt_visible(number)) console_present();
}

/**
 * @brief Select the framebuffer owner and restore a VT's text state when visible.
 * @param number Virtual terminal from one through six.
 * @param graphical True if the VT's graphical session owns the display.
 */
void console_vt_activate(uint32_t number, bool graphical)
{
    bool restored = false;
    if (number < 1u || number > CONSOLE_VT_COUNT) return;
    if (console_vga_text_mode) {
        console_active_vt=number;
        console_vt_graphical=graphical;
        console_service_logs_only=true;
        if (graphical) {
            if (!console_restore_graphic_frame(number)) {
                framebuffer_clear(0);
                framebuffer_present();
            }
        } else vga_console_activate();
        return;
    }
    bool preserve_text = !graphical && !console_vt_graphical &&
        (console_active_vt == number || (!console_active_vt && number == 1u));
    if (!console_active_vt) {
        struct console_vt_text *boot_screen = &vt_text[0];
        boot_screen->length = 0;
        size_t start = console_log_replay_start();
        if (start < log_len) {
            size_t offset = (log_start + start) % CONSOLE_LOG_CAP;
            size_t len = log_len - start;
            size_t first = CONSOLE_LOG_CAP - offset;
            if (first > len) first = len;
            fb_console_store_output(boot_screen, log_buffer + offset, first);
            if (first < len) fb_console_store_output(boot_screen, log_buffer, len - first);
        }
    }
    if (console_vt_graphical && !graphical) console_save_graphic_frame();
    fb_console_hide_tty_cursor();
    if (!preserve_text) fb_console_save_active_text();
    console_active_vt = number;
    console_vt_graphical = graphical;
    console_service_logs_only = true;
    fb_console_tty_cursor_active = !graphical;
    if (!framebuffer_get()->available) return;
    if (graphical) {
        restored = console_restore_graphic_frame(number);
        if (!restored) {
            framebuffer_clear(0u);
            framebuffer_present();
        }
        return;
    }
    if (!fb_console_enabled) return;
    if (preserve_text) {
        console_present();
        return;
    }
    fb_console_buffer_visible();
    struct console_vt_surface *surface = fb_console_vt_surface(number);
    if (surface) fb_console_render_target = &surface->frame;
    if (surface && surface->initialized) fb_console_state_restore(&surface->state);
    else fb_console_replay_terminal(number);
    surface = fb_console_vt_surface(number);
    fb_console_render_target = NULL;
    if (surface) {
        fb_console_state_save(&surface->state);
        surface->initialized = true;
        fb_console_copy_surface(fb_console_framebuffer(), &surface->frame);
    }
    const struct framebuffer *active = framebuffer_get();
    fb_console_mark_damage(0, 0, active->width, active->height);
    console_present();
}

/** @brief Leave a failed VGA transition uncommitted by the VT ownership layer. */
int console_prepare_vt(bool graphical)
{
    if (!console_vga_text_mode) return 0;
    if (console_vt_graphical && !graphical) console_save_graphic_frame();
    return vga_console_switch(graphical);
}

void console_vt_deallocate(uint32_t number)
{
    if (!number || number > CONSOLE_VT_COUNT || number == console_active_vt) return;
    struct console_vt_text *text = &vt_text[number - 1];
    kernel_free(text->bytes);
    *text = (struct console_vt_text){0};
    for (unsigned int i = 0; i < 2; i++) {
        struct console_vt_surface *surface = &console_vt_surfaces[number - 1][i];
        kernel_free(surface->frame.pixels);
        *surface = (struct console_vt_surface){0};
    }
}

void console_vt_dimensions(unsigned int *cols, unsigned int *rows)
{
    *cols = !console_vga_text_mode && fb_cols ? fb_cols : 80;
    *rows = !console_vga_text_mode && fb_rows ? fb_rows : 25;
}
