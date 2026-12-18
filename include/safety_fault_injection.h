#ifndef SAFETY_FAULT_INJECTION_H
#define SAFETY_FAULT_INJECTION_H

/*
 * Deterministic, opt-in raw-command timeout injection for safety-path tests.
 * It is inert unless a node explicitly enables it in its configuration.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool enabled;
    bool activated;
    uint64_t start_us;
    uint64_t activate_after_us;
} SafetyFaultInjection;

void safety_fault_injection_init(SafetyFaultInjection* injection,
                                 bool enabled,
                                 uint64_t activate_after_us);

void safety_fault_injection_start(SafetyFaultInjection* injection,
                                  uint64_t now_us);

/* Returns true once activation time has passed; callers must drop raw commands. */
bool safety_fault_injection_drop_raw_command(SafetyFaultInjection* injection,
                                             uint64_t now_us);

/* A moving vehicle with no raw command past timeout requires a safety action. */
bool safety_raw_command_timeout_expired(uint64_t now_us,
                                        uint64_t last_raw_command_us,
                                        bool vehicle_moving,
                                        uint64_t timeout_us);

/*
 * Raw-command watchdog latch (③ R2 H1).
 *
 * The old node-local `timeout_action_sent` bool was set on the first
 * timeout and never reset: after stall recovery / data-flow resume, a
 * second raw-command timeout while moving never re-fired L3 — the
 * watchdog worked exactly once per process lifetime. This state
 * machine owns the latch so the reset paths are explicit and unit
 * testable:
 *   - on_message: data flow resumed -> latch reset;
 *   - on_recovered: degrade gate recovered (stall recovery) -> reset,
 *     so moving again without commands re-fires;
 *   - check: fires at most once per timeout episode.
 * Timestamps must be monotonic wall clock (not sim clock): a paused
 * simulation must not freeze the timeout judgement.
 */
typedef struct {
    uint64_t last_message_us;
    bool     timeout_action_sent;
} SafetyRawCmdWatchdog;

void safety_raw_cmd_watchdog_init(SafetyRawCmdWatchdog* watchdog,
                                  uint64_t now_us);
void safety_raw_cmd_watchdog_on_message(SafetyRawCmdWatchdog* watchdog,
                                        uint64_t now_us);
void safety_raw_cmd_watchdog_on_recovered(SafetyRawCmdWatchdog* watchdog);
/* Returns true exactly once per timeout episode when the caller must
 * publish the L3 emergency stop. */
bool safety_raw_cmd_watchdog_check(SafetyRawCmdWatchdog* watchdog,
                                   uint64_t now_us,
                                   bool vehicle_moving,
                                   uint64_t timeout_us);

#ifdef __cplusplus
}
#endif

#endif /* SAFETY_FAULT_INJECTION_H */
