/*
 * ReliefOS kernel console interface: declares early and diagnostic output.
 * Provides formatted console logging used before and during userland startup.
 */
#ifndef RELIEFNT_CONSOLE_H
#define RELIEFNT_CONSOLE_H

#include <reliefnt/types.h>
#include <reliefos/kernel_log.h>

/**
 * @brief Set up the kernel console backend before any output is written.
 */
void console_init(void);
struct printk_record;
/**
 * @brief Attempt a bounded drain of the canonical log ring without waiting for ownership.
 * @return True if acquired or the consoles are already caught up.
 */
bool console_log_flush(void);
/**
 * @brief Print a fatal record directly on the emergency serial path.
 * @param record Complete formatted message and its priority and time.
 */
void console_log_emergency(const struct printk_record *record);
/**
 * @brief Check the current console filter.
 * @param priority Syslog facility and severity.
 * @return True if the record is eligible for presentation.
 */
bool console_log_would_show(unsigned priority);
/**
 * @brief Check the serial output selected by the boot logging policy.
 * @return True if normal kernel logs are routed to serial.
 */
bool console_log_serial_selected(void);

enum printk_console_target {
    PRINTK_CONSOLE_VT = 1u << 0,
    PRINTK_CONSOLE_SERIAL = 1u << 1,
};
/**
 * @brief Deliver an encoded line to the selected console drivers.
 * @param text Resident source bytes. @param length Byte count.
 * @param important Whether the record may use reserved queue capacity.
 * @param targets Bitmask of the selected printk_console_target values.
 */
void printk_console_write(const char *text, size_t length, bool important,
                           unsigned int targets);
/**
 * @brief Write diagnostic bytes to the early serial device without console locks.
 * @param text Resident source bytes. @param length Byte count.
 */
void printk_console_write_emergency(const char *text, size_t length);
/**
 * @brief Render one encoded record on the local VT.
 * @param text Resident source bytes. @param length Byte count.
 */
void console_emit_display(const char *text, size_t length);
/**
 * @brief Mirror system-console output to serial without adding kernel log records.
 * @param s Bytes already accepted by the console terminal; need not be NUL-terminated.
 * @param len Number of bytes to mirror.
 */
void console_serial_write_len(const char *s, size_t len);
/** @brief Record text emitted by a VT and immediately present a visible VT. */
void console_vt_write(uint32_t number, const char *s, size_t len);
/** @brief Render a chunk without publishing the display.
 * @param number One-based destination VT.
 * @param s Bytes to append, with no required terminator. @param len Byte count.
 * Caller holds TTY execution ownership through the final console_vt_flush().
 */
void console_vt_append(uint32_t number, const char *s, size_t len);
/** @brief Publish pending output or coalesce repeated buffered scrolls for one tick.
 * @param number One-based destination VT. Caller holds TTY execution ownership.
 */
void console_vt_flush(uint32_t number);
/** @brief Present the active text VT or yield the framebuffer to graphics. */
void console_vt_activate(uint32_t number, bool graphical);
/** @brief Release a text console's backing stores after it becomes unused. */
void console_vt_deallocate(uint32_t number);
/** @brief Return the text renderer's current grid in character cells. */
void console_vt_dimensions(unsigned int *cols, unsigned int *rows);
/** @brief True when the hardware VGA terminal was successfully bound. */
extern bool console_vga_text_mode;
/** @brief Prepare an opt-in VGA display transaction before committing VT ownership.
 * @param graphical New ownership. @return Zero or a negative error; default
 * framebuffer consoles are a no-op. Caller holds the execution transaction. */
int console_prepare_vt(bool graphical);
/** @brief Configure VGA when requested or needed as a legacy no-framebuffer fallback.
 * @param cmdline Boot command line. @param legacy_boot Non-EFI firmware handoff. */
void vga_console_configure(const char *cmdline, bool legacy_boot);
/** @brief Encode navigation/function keys using either backend's DEC cursor mode.
 * @param vt Fixed console 1..6. @param keycode Linux input key code.
 * @param modifiers xterm modifier value, 1..8. @param bytes Eight writable bytes.
 * @return Encoded length, or zero to use the unchanged ordinary key translator.
 * Caller holds TTY execution ownership. */
unsigned vga_console_key(uint32_t vt, uint16_t keycode, unsigned modifiers, char *bytes);

/** Original display owner captured before a fatal console takeover. */
struct console_panic_context {
    uint32_t vt;
    bool graphical;
};
/**
 * @brief Take over the current display without allocation or ordinary locks.
 * The panic owner must mask interrupts and stop other CPUs before calling.
 * @return Original VT number (zero during boot) and graphical ownership.
 */
struct console_panic_context console_panic_begin(void);
/**
 * @brief Write literal panic text on black, recording it on the current VT.
 * @param text Bytes with no terminal control sequences.
 * @param length Number of bytes to consume.
 * @param foreground Logical RGB foreground; red/yellow/white select ANSI colors.
 */
void console_panic_write(const char *text, size_t length, uint32_t foreground);
/** @brief Publish panic pixels with bounded hardware polling and no locks. */
void console_panic_flush(void);
/** @brief Select black VGA text attributes, preserving a valid text cursor. */
void vga_panic_begin(void);
/**
 * @brief Write one literal VGA panic byte with a black background.
 * @param ch ASCII byte to render.
 * @param foreground VGA foreground index, low four bits only.
 */
void vga_panic_putc(char ch, uint8_t foreground);
/**
 * @brief Format INFO-level kernel diagnostics.
 */
void console_printf(const char *fmt, ...);

/** @brief Set the logging policy on the BSP before concurrent output begins.
 * @param cmdline NUL-terminated boot arguments, or NULL for defaults.
 */
void console_log_configure(const char *cmdline);
/** @brief Check the current logging policy without taking a lock.
 * @param level Severity of the proposed record.
 * @return True when the severity is enabled for console presentation.
 */
bool console_log_enabled(enum console_log_level level);
/** @brief Format and publish bounded kernel records to enabled sinks.
 * @param level Severity of the record.
 * @param fmt NUL-terminated kernel format string, with matching arguments.
 */
void console_log(enum console_log_level level, const char *fmt, ...);
/** @brief Submit a literal driver message using its optional legacy level prefix.
 * @param text NUL-terminated message or NULL.
 */
void console_log_write(const char *text);

#define console_debug(...) console_log(CONSOLE_LOG_DEBUG, __VA_ARGS__)
#define console_info(...) console_log(CONSOLE_LOG_INFO, __VA_ARGS__)
#define console_warn(...) console_log(CONSOLE_LOG_WARN, __VA_ARGS__)
#define console_error(...) console_log(CONSOLE_LOG_ERROR, __VA_ARGS__)
#define console_fatal(...) console_log(CONSOLE_LOG_FATAL, __VA_ARGS__)
/**
 * @brief Route console output to the framebuffer, replaying the boot log.
 */
void console_enable_framebuffer(void);
/**
 * @brief Turn off framebuffer output and fall back to another backend.
 */
void console_disable_framebuffer(void);
/**
 * @brief Remove boot logos and replay diagnostics over the full text screen.
 * Called by the BSP before userspace runs, with console access serialized.
 * Later framebuffer re-enables and VT switches keep the full text area.
 */
void console_boot_complete(void);
/**
 * @brief Route console output to the legacy VGA text buffer.
 */
void console_enable_vga_fallback(void);
/** @brief Initialize legacy text output using the shared supervisor mapping.
 * @return True when the VGA text aperture is ready for use.
 */
bool vga_init(void);
/**
 * @brief Write one character to the VGA text buffer, handling newlines and scrolling.
 */
void vga_putc(char ch);
/**
 * @brief Write a string into the VGA text buffer at column x, row y.
 */
void vga_write_at(uint8_t x, uint8_t y, const char *s);

#endif
