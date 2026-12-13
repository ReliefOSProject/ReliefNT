#ifndef RELIEFNT_TIME_DISCIPLINE_H
#define RELIEFNT_TIME_DISCIPLINE_H
#include <reliefnt/types.h>
struct linux_timex;
struct linux_timespec;
/** @brief Reset phase/adjtime after a clock step, retaining oscillator calibration. */
void time_discipline_clear(void);
/** @brief Return the next disciplined tick duration in nanoseconds. Caller holds the clock lock. */
uint64_t time_discipline_tick_ns(void);
/** @brief Peek at the next disciplined tick duration without changing state. */
uint64_t time_discipline_peek_tick_ns(void);
/** @brief Update discipline across a nonempty range of crossed UTC seconds.
 * @param first First crossed second, before leap correction.
 * @param last Last crossed second, before leap correction.
 * @return Signed leap correction, once per event. Caller holds the clock lock.
 */
int time_discipline_seconds(uint64_t first, uint64_t last);
/** @brief Advance discipline at a single wall-second boundary.
 * @param seconds Crossed UTC second, before leap correction.
 * @return Signed leap correction, once per event. Caller holds the clock lock.
 */
static inline int time_discipline_second(uint64_t seconds)
{ return time_discipline_seconds(seconds, seconds); }
/** @brief Read/change native timex state, requiring privilege for mutation. Clock lock held. */
int time_discipline_adjust(struct linux_timex *value, const struct linux_timespec *now, bool privileged);
/** @brief Return the current UTC-to-TAI offset. Clock lock held. */
int time_discipline_tai(void);
#endif
