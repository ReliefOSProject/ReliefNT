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
/** @brief Attempt a bounded, non-waiting drain of the shared printk ring. */
bool console_log_flush(void);
/** @brief Send a fatal record directly through the emergency serial path. */
void console_log_emergency(const struct printk_record *record);
/** @brief Check whether the current policy presents this syslog priority. */
bool console_log_would_show(unsigned priority);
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
 * @param vt Fixed console 1..6. @param keycode Normalized keyboard make code.
 * @param modifiers xterm modifier value, 1..8. @param bytes Eight writable bytes.
 * @return Encoded length, or zero to use the unchanged ordinary key translator.
 * Caller holds TTY execution ownership. */
unsigned vga_console_key(uint32_t vt, uint8_t keycode, unsigned modifiers, char *bytes);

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
/**
 * @brief Write a string to the serial backend (or the early COM1 fallback).
 */
void serial_write(const char *s);
/**
 * @brief Initialize the legacy VGA text-mode console.
 */
void vga_init(void);
/**
 * @brief Write one character to the VGA text buffer, handling newlines and scrolling.
 */
void vga_putc(char ch);
/**
 * @brief Write a string into the VGA text buffer at column x, row y.
 */
void vga_write_at(uint8_t x, uint8_t y, const char *s);

#endif
