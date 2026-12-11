/**
 * @file main.cpp
 * @brief BlueBuzzah Firmware - Main Application
 * @version 2.0.0
 * @platform Adafruit Feather nRF52840 Express (v2), ESP32-S3-WROOM-1U-N8R8 (v3)
 *
 * Therapy engine with pattern generation and execution:
 * - PRIMARY mode: Generates patterns and sends to SECONDARY
 * - SECONDARY mode: Receives and executes macrocycle batches
 * - Pattern types: RNDP, Sequential, Mirrored
 * - BLE synchronization between devices
 *
 * Configuration:
 * - Role is stored in SETTINGS_FILE, set over serial with SET_ROLE:PRIMARY|SECONDARY
 * - Or hold USER button during boot for SECONDARY mode (boards with USER_BUTTON_ENABLED)
 * - Send "TEST" command via BLE to begin therapy test
 */

#include <Arduino.h>
#include <atomic>
#include "platform.h"  // Platform primitives + FreeRTOS for motor task
#include "fs_backend.h"
#include "power_controller.h"
#include "config.h"
#include "types.h"
#include "hardware.h"
#include "ble_manager.h"
#include "sync_protocol.h"
#include "therapy_engine.h"
#include "state_machine.h"
#include "menu_controller.h"
#include "profile_manager.h"
#include "latency_metrics.h"
#include "deferred_queue.h"
#include "activation_queue.h"
#include "motor_event_buffer.h"
#include "hires_clock.h"
#include "radio_anchor.h"

// =============================================================================
// CONFIGURATION
// =============================================================================

// USER button (active LOW; only present on boards with USER_BUTTON_ENABLED)
#if USER_BUTTON_ENABLED
#define USER_BUTTON_PIN USER_BUTTON_PIN_OVERRIDE
#endif

// =============================================================================
// GLOBAL INSTANCES
// =============================================================================

HapticController haptic;
BatteryMonitor battery;
LEDController led;
PowerController power;
BLEManager ble;
TherapyEngine therapy;
TherapyStateMachine stateMachine;
MenuController menu;
ProfileManager profiles;
SimpleSyncProtocol syncProtocol;

// =============================================================================
// STATE VARIABLES
// =============================================================================

DeviceRole deviceRole = DeviceRole::PRIMARY;
bool hardwareReady = false;
bool bleReady = false;

// Timing
uint32_t lastBatteryCheck = 0;
volatile bool g_batteryCheckNow = true;  // check on the first idle loop, and when the SECONDARY connects

// This glove's battery level, from motor-idle readings only. On the PRIMARY,
// g_secondaryBatteryLevel is the level the SECONDARY reports with each push.
// They drive the LED, the LOW/CRITICAL_BATTERY states and the start gate.
BatteryTracker g_battery;
volatile float g_trustedBatteryVoltage = 0.0f;  // last motor-idle reading; GET_BATTERY replies with it
volatile BatteryLevel g_secondaryBatteryLevel = BatteryLevel::NORMAL;

// Boot hardware fault (no working motor driver or no motor task): this glove
// sits in ERROR until reboot. The v3 boot motor check only warns, never sets
// it. On the PRIMARY, g_secondaryFault is the SECONDARY's GLOVE_ERROR report.
// Either refuses starts.
bool g_hardwareFault = false;
volatile bool g_secondaryFault = false;

// The SECONDARY's boot motor check (PRIMARY, v3), reported as INFO MOTS.
// Empty until it reports. The BLE task writes it and loop() reads it, both
// inside a critical section.
char g_secondaryMotorChecks[MOTOR_CHECKS_BUFFER_SIZE] = "";

// Latest MC_ACK (PRIMARY). The BLE task only stashes it; loop() takes it, acts
// and prints. Both sides copy the whole struct inside a critical section.
// ponytail: one slot. A second ACK before loop() runs replaces the first,
// which by then is about an older macrocycle than the last one sent
struct MacrocycleAckStash {
    uint32_t seq;
    int32_t marginMs;
    MacrocycleAckStatus status;
    bool pending;
};
MacrocycleAckStash g_ackStash = {};
// Loop task only. A skip applies only to the last macrocycle sent, so a late
// ACK never clears a newer macrocycle's events
uint32_t g_lastSentMacrocycleSeq = 0;
uint64_t g_lastSentMacrocycleBaseUs = 0;
uint8_t g_consecutiveRejections = 0;  // rejected, or never sent for lack of clock sync

uint32_t lastKeepalive = 0;        // Time of last keepalive PING sent (PRIMARY)
uint32_t lastStatusPrint = 0;

// Connection state
bool wasConnected = false;

// Therapy state tracking (for detecting session end)
bool wasTherapyRunning = false;

// Boot window auto-start tracking (PRIMARY only)
// When SECONDARY connects but phone doesn't within 30s, auto-start therapy
// SP-H1 fix: Mark as volatile since written in BLE callback, read in loop
volatile uint32_t bootWindowStart = 0;    // When SECONDARY connected (starts countdown)
volatile bool bootWindowActive = false;   // Whether we're waiting for phone
bool autoStartTriggered = false; // Prevent repeated auto-starts (only accessed from main loop)

// Sync validity delayed start (PRIMARY only)
// If sync not valid when auto-start triggers, retry after 1 second
bool autoStartScheduled = false;   // Whether we're waiting to retry auto-start
uint32_t autoStartTime = 0;        // When to retry auto-start (millis)
uint8_t g_autoStartRetryCount = 0; // Auto-start sync retry counter (reset on SECONDARY disconnect)

// Keepalive monitoring (bidirectional via PING/PONG)
// MUST be volatile: updated in BLE callback context, read in main loop
volatile uint32_t lastKeepaliveReceived = 0;  // SECONDARY: Last PING/BUZZ from PRIMARY
volatile uint32_t lastSecondaryKeepalive = 0; // PRIMARY: Last PONG from SECONDARY
uint32_t g_secondaryConnectedAt = 0;          // PRIMARY: millis() of the current SECONDARY link's IDENTIFY
volatile uint32_t g_lastMacrocycleReceivedMs = 0; // SECONDARY: last MACROCYCLE (therapy data) rx

// A SECONDARY receiving macrocycles this recently is following an active session.
// One macrocycle covers a full buzz cycle plus its relax period (~3.4s with the
// default profiles), so the window must span more than one period - at 1s the
// recovery path rarely saw "therapy active".
static constexpr uint32_t MACROCYCLE_ACTIVE_WINDOW_MS = 8000;

// PRIMARY-side keepalive timeout
// Aligned with SECONDARY's KEEPALIVE_TIMEOUT_MS (6000) to prevent race conditions
// where PRIMARY shuts down before SECONDARY has timed out
static constexpr uint32_t PRIMARY_KEEPALIVE_TIMEOUT_MS = 6000; // 6 seconds

// PING/PONG latency measurement (PRIMARY only)
// MUST be volatile: written in main loop, read in BLE callback
volatile uint64_t pingStartTime = 0; // Timestamp when PING was sent (micros)
volatile uint64_t pingT1 = 0;        // T1 for PTP offset calculation
volatile uint32_t pingSeq = 0;       // Sequence id of the in-flight PING (32-bit: naturally atomic on Cortex-M4)

// SP-C5 fix: Use binary semaphore instead of volatile bool to prevent missed signals
// Old pattern had race: callback sets true, loop reads+clears, callback sets again, signal lost
SemaphoreHandle_t safetyShutdownSema = nullptr;

// Debug flash state (synchronized LED flash at macrocycle start)
bool debugFlashActive = false;
uint32_t debugFlashEndTime = 0;
RGBColor savedLedColor;
LEDPattern savedLedPattern = LEDPattern::SOLID;

// Pending PTP-scheduled flash (non-blocking - checked in loop())
// These must be volatile: written in BLE callback, read in main loop
static volatile bool g_pendingFlashActive = false;
static volatile uint64_t g_pendingFlashTime = 0;

// PHY change detection (SECONDARY only - resets RTT statistics on PHY upgrade)
// Written in BLE event callback context, read in main loop
static volatile bool g_phyChangeDetected = false;
static volatile uint8_t g_newPhy = 0;  // 1=1M, 2=2M, 4=Coded

// When CONNECTION_LOST was entered (set in onStateChange, which can run in
// BLE-callback context; consumed by loop() to demote to IDLE after timeout)
static volatile uint32_t g_connectionLostAt = 0;

// Finger names for display, indexed by finger id (thumb only used at 5 actuators)
const char *FINGER_NAMES[] = {"Index", "Middle", "Ring", "Pinky", "Thumb"};

// =============================================================================
// ATOMIC 64-BIT ACCESS HELPERS
// =============================================================================
// On 32-bit ARM, 64-bit reads/writes are NOT atomic. A read can see a
// partially-written value (torn read) when the write is interrupted mid-update.
// These helpers disable interrupts to ensure atomic access.

static inline uint64_t atomicRead64(volatile uint64_t* ptr) {
    PLATFORM_CRITICAL_ENTER();
    uint64_t val = *ptr;
    PLATFORM_CRITICAL_EXIT();
    return val;
}

static inline void atomicWrite64(volatile uint64_t* ptr, uint64_t val) {
    PLATFORM_CRITICAL_ENTER();
    *ptr = val;
    PLATFORM_CRITICAL_EXIT();
}

// =============================================================================
// FREERTOS MOTOR TASK
// =============================================================================
// High-priority task (Priority 4/HIGHEST) for motor events.
// Uses FreeRTOS timing + busy-wait for sub-millisecond precision.
// Handles BOTH activations AND deactivations from unified event queue.

static TaskHandle_t motorTaskHandle = nullptr;

/**
 * @brief Pre-select the next activation's I2C channel
 *
 * Called after a DEACTIVATE to prepare for the next ACTIVATE.
 * This moves the mux selection and frequency setup OFF the critical path,
 * reducing activation latency from ~500μs to ~100μs.
 */
static void preSelectNextActivation() {
    MotorEvent nextEvent;
    if (activationQueue.peekNextEvent(nextEvent) &&
        nextEvent.type == MotorEventType::ACTIVATE &&
        haptic.isEnabled(nextEvent.finger)) {
        // Pre-select channel and set frequency (non-critical path)
        if (haptic.selectChannelPersistent(nextEvent.finger)) {
            haptic.setFrequencyDirect(nextEvent.finger, nextEvent.frequencyHz);
        }
    }
}

/**
 * @brief Execute a motor event (activation or deactivation)
 * @param event The motor event to execute
 *
 * M1 fix: Captures lateness AFTER motor I2C operations for accurate timing.
 * H6 fix: Handles 64-bit lateness values correctly in printf.
 * Uses I2C pre-selection for faster activation when available.
 */
static void executeMotorEvent(const MotorEvent& event) {
#if SYNC_DEBUG_GPIO_ENABLED
    if (event.type == MotorEventType::ACTIVATE) {
        // Tracked level instead of digitalToggle(): the ESP32 core has none.
        static bool syncDebugLevel = false;
        syncDebugLevel = !syncDebugLevel;
        digitalWrite(SYNC_DEBUG_GPIO_PIN, syncDebugLevel ? HIGH : LOW);
    }
#endif
    uint64_t beforeOp = getMicros();

    if (event.type == MotorEventType::ACTIVATE) {
        if (haptic.isEnabled(event.finger)) {
            // Check if this finger is pre-selected for fast-path activation
            bool usedFastPath = false;
            if (haptic.getPreSelectedFinger() == static_cast<int8_t>(event.finger)) {
                // Fast path: Channel already selected, frequency already set
                // Just write RTP value (~100μs vs ~500μs for full path)
                haptic.activatePreSelected(event.finger, event.amplitude);
                haptic.closeAllChannels();  // Close after activation for bus safety
                usedFastPath = true;
            } else {
                // Slow path: Full mux selection + frequency set + activate
                haptic.setFrequency(event.finger, event.frequencyHz);
                haptic.activate(event.finger, event.amplitude);
            }

            // M1 fix: Capture time AFTER I2C ops for true lateness
            uint64_t afterOp = getMicros();
            int64_t drift_us = static_cast<int64_t>(afterOp - event.timeUs);

            // Record latency metrics (if enabled)
            if (latencyMetrics.enabled) {
                latencyMetrics.recordExecution(static_cast<int32_t>(drift_us));
            }

            if (profiles.getDebugMode()) {
                // H6 fix: Handle 64-bit lateness (split into seconds + microseconds if large)
                if (drift_us >= 0 && drift_us < 1000000) {
                    Serial.printf("[MOTOR_TASK] ACTIVATE F%d A%d @%dHz (drift: %ldus)%s\n",
                                  event.finger, event.amplitude, event.frequencyHz,
                                  static_cast<long>(drift_us),
                                  usedFastPath ? " [FAST]" : "");
                } else {
                    // Large or negative drift - print with more precision
                    Serial.printf("[MOTOR_TASK] ACTIVATE F%d A%d @%dHz (drift: %ld.%06ldus)%s\n",
                                  event.finger, event.amplitude, event.frequencyHz,
                                  static_cast<long>(drift_us / 1000000),
                                  static_cast<long>(drift_us % 1000000),
                                  usedFastPath ? " [FAST]" : "");
                }
            }
        }
    } else {
        haptic.deactivate(event.finger);

        // M1 fix: Capture time AFTER I2C ops for true drift measurement
        uint64_t afterOp = getMicros();
        int64_t drift_us = static_cast<int64_t>(afterOp - event.timeUs);

        // Record latency metrics for deactivation (if enabled)
        // Note: Deactivation timing is less critical than activation for bilateral sync,
        // but we record it for completeness and to track overall timing precision
        if (latencyMetrics.enabled) {
            latencyMetrics.recordExecution(static_cast<int32_t>(drift_us));
        }

        if (profiles.getDebugMode()) {
            // H6 fix: Handle 64-bit drift
            if (drift_us >= 0 && drift_us < 1000000) {
                Serial.printf("[MOTOR_TASK] DEACTIVATE F%d (drift: %ldus)\n",
                              event.finger, static_cast<long>(drift_us));
            } else {
                Serial.printf("[MOTOR_TASK] DEACTIVATE F%d (drift: %ld.%06ldus)\n",
                              event.finger,
                              static_cast<long>(drift_us / 1000000),
                              static_cast<long>(drift_us % 1000000));
            }
        }

        // Pre-select next activation's channel while we have time
        // This moves mux selection OFF the critical path for the next ACTIVATE
        preSelectNextActivation();
    }
    (void)beforeOp;  // Suppress unused warning if debug mode off
}

// Late activations the motor task dropped. Reported from loop(): a USB
// serial write can block, and the motor task must never wait on it
static std::atomic<uint32_t> g_lateActivationsDropped{0};

/**
 * @brief Execute an event, unless it is an activation more than
 * MACROCYCLE_LATE_EVENT_TOLERANCE_US late (e.g. loop() stalled before
 * forwarding it): the other glove played it on time, so it is dropped. Its
 * deactivation still runs, harmless on a motor that is off.
 */
static void executeOrDropMotorEvent(const MotorEvent& event) {
    const int64_t lateUs = static_cast<int64_t>(getMicros() - event.timeUs);
    if (event.type == MotorEventType::ACTIVATE && lateUs > MACROCYCLE_LATE_EVENT_TOLERANCE_US) {
        if (latencyMetrics.enabled) {
            latencyMetrics.recordExecution(static_cast<int32_t>(lateUs));
        }
        g_lateActivationsDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    executeMotorEvent(event);
}

/**
 * @brief High-priority motor task for event-driven activations/deactivations
 *
 * Runs at Priority 4 (HIGHEST) to preempt main loop (Priority 1).
 * Uses FreeRTOS timing for coarse delays, busy-wait for final precision.
 * Processes events from unified ActivationQueue.
 *
 * Bug fixes applied:
 * - C5: Fixed integer underflow in time calculation
 * - H1: Re-capture timestamp after FreeRTOS sleep
 * - H2: Re-check queue before busy-wait for earlier events
 */
static void motorTask(void* pvParameters) {
    (void)pvParameters;

    // TP-4: Wait for initialization signal before processing events
    // This ensures activationQueue.begin() has completed before we access the queue
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    Serial.println(F("[MOTOR_TASK] Initialization complete, entering main loop"));

    for (;;) {
        MotorEvent event;

        // Check if there are any events in the queue
        if (!activationQueue.peekNextEvent(event)) {
            // No events - block until notified of new event
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        // Calculate time until event
        // C5 fix: Subtract in uint64_t space first, then cast to int64_t
        // This correctly handles both future (positive) and past (negative) events
        uint64_t now = getMicros();
        int64_t delayUs = static_cast<int64_t>(event.timeUs - now);

        if (delayUs <= 0) {
            // Event time already passed - execute immediately
            if (activationQueue.dequeueNextEvent(event)) {
                executeOrDropMotorEvent(event);
            }
            continue;
        }

        if (delayUs > 2000) {
            // Use the idle window to pre-select the upcoming activation's I2C
            // channel + frequency. Covers the FIRST event of a macrocycle,
            // which otherwise always takes the ~500us slow path (pre-selection
            // normally only happens after a DEACTIVATE). All I2C stays in
            // motor-task context.
            if (event.type == MotorEventType::ACTIVATE &&
                haptic.isEnabled(event.finger) &&
                haptic.getPreSelectedFinger() != static_cast<int8_t>(event.finger)) {
                if (haptic.selectChannelPersistent(event.finger)) {
                    haptic.setFrequencyDirect(event.finger, event.frequencyHz);
                }
                continue;  // Re-evaluate timing - pre-selection took ~200-300us
            }

            // Event is far away (>2ms) - use FreeRTOS sleep
            // Sleep until 1ms before event, then busy-wait
            TickType_t ticks = pdMS_TO_TICKS((delayUs - 1000) / 1000);
            if (ticks > 0) {
                // Wake early if new event is enqueued (may be earlier than current)
                ulTaskNotifyTake(pdTRUE, ticks);
                // H1 fix: Re-capture time after sleep - original `now` is stale
                continue;  // Re-check queue in case new event is earlier
            }
        }

        // H2 fix: Re-check queue before busy-wait to ensure this is still earliest event
        // A new, earlier event may have been enqueued while we were checking timing
        MotorEvent recheckEvent;
        if (activationQueue.peekNextEvent(recheckEvent) &&
            recheckEvent.timeUs < event.timeUs) {
            // Earlier event exists - restart loop to process it first
            continue;
        }

        // Event is close (<2ms) - busy-wait for precision
        while (getMicros() < event.timeUs) {
            taskYIELD();  // Allow other tasks to run briefly
        }

        // Execute event - dequeue first to ensure we get the same event we peeked
        if (activationQueue.dequeueNextEvent(event)) {
            executeOrDropMotorEvent(event);
        }
    }
}

// =============================================================================
// FUNCTION DECLARATIONS
// =============================================================================

void printBanner();
DeviceRole determineRole();
bool initializeHardware();
bool initializeBLE();
bool initializeTherapy();
void printStatus();
void startTherapyTest();
void stopTherapyTest();
void autoStartTherapy();

// PING/PONG provides keepalive + clock sync (PRIMARY only)
void sendPing();

// BLE Callbacks
void onBLEConnect(uint16_t connHandle, ConnectionType type);
void onBLEDisconnect(uint16_t connHandle, ConnectionType type, uint8_t reason);
void onBLEMessage(uint16_t connHandle, const char *message, uint64_t rxTimestamp);
void onTxStamped(TxStampKind kind, uint32_t seqId, uint64_t txTimeUs);

// Menu command deferral (see definitions above onBLEMessage)
bool enqueueMenuCommand(const char *message, bool allowInternal);
void processPendingMenuCommand();

// Therapy Callbacks
void onSendMacrocycle(const Macrocycle& macrocycle);
void onActivate(uint8_t finger, uint8_t amplitude);
void onDeactivate(uint8_t finger);
void onCycleComplete(uint32_t cycleCount);
void onMacrocycleStart(uint32_t macrocycleCount);

// Local scheduling callbacks (FreeRTOS motor task)
void onScheduleActivation(uint64_t activateTimeUs, uint8_t finger, uint8_t amplitude, uint16_t durationMs, uint16_t frequencyHz);
void onStartScheduling();
bool onIsSchedulingComplete();
uint32_t onGetLeadTime();

// State Machine Callback
void onStateChange(const StateTransition &transition);

// Menu Controller Callbacks
void onMenuSendResponse(const char *response);
void onMenuSendToSecondary(const char *message);
void restartAfterTxDrain();
void stopSessionFromPhone();
void resetDevice();
bool phoneStartSyncReady();

// SECONDARY Keepalive Timeout
void handleKeepaliveTimeout();

// Debug flash helper
void triggerDebugFlash();

// Deferred Work Executor
void executeDeferredWork(DeferredWorkType type, uint8_t p1, uint8_t p2, uint32_t p3);

// Serial-Only Commands (not available via BLE)
void handleSerialCommand(const char *command);

#if defined(BOARD_BLUEBUZZAH_NRF52)
// BLE Event Callback (PHY change detection; SoftDevice-specific)
void onBLEEvent(ble_evt_t* evt);
#endif

// Role Configuration Wait (blocks until role is set)
void waitForRoleConfiguration();

// Safety shutdown helper (centralized motor stop sequence)
void safeMotorShutdown(SessionEndReason reason = SessionEndReason::STOPPED);
void stopSessionFromPrimary(SessionEndReason reason);
bool batteryAllowsSession();
const char *gloveErrorReply();
const char *motorCheckReply(bool secondary);
BatteryLevel batteryLevelOf(bool secondary);
void reconcileBatteryState();
void applyLed();
static void setLed(const RGBColor &color, LEDPattern pattern);
void holdLed(const RGBColor &color, LEDPattern pattern, uint32_t durationMs);

// =============================================================================
// ROLE CONFIGURATION WAIT
// =============================================================================

/**
 * @brief Block boot and wait for role configuration via Serial
 *
 * Called when device boots without a stored role. Blinks LED orange
 * and waits for SET_ROLE:PRIMARY or SET_ROLE:SECONDARY command.
 * Device auto-reboots after role is saved.
 */
void waitForRoleConfiguration()
{
    Serial.println(F("\n========================================"));
    Serial.println(F(" DEVICE NOT CONFIGURED"));
    Serial.println(F("========================================"));
    Serial.println(F("Role not set. Send one of:"));
    Serial.println(F("  SET_ROLE:PRIMARY"));
    Serial.println(F("  SET_ROLE:SECONDARY"));
    Serial.println(F("\nDevice will reboot after configuration."));
    Serial.println(F("========================================\n"));
    Serial.println(F("[READY]"));  // the Updater waits for this before SET_ROLE

    // Use slow blink orange pattern for unconfigured state
    led.setPattern(Colors::ORANGE, LEDPattern::BLINK_SLOW);

    while (true)
    {
        // Update LED pattern animation
        led.update();

        // Check for serial input
        if (Serial.available())
        {
            String input = Serial.readStringUntil('\n');
            input.trim();

            // Only process SET_ROLE commands
            if (input.startsWith("SET_ROLE:"))
            {
                handleSerialCommand(input.c_str());
                // handleSerialCommand will reboot after saving
            }
            else if (input.length() > 0)
            {
                Serial.println(F("[CONFIG] Only SET_ROLE command accepted."));
                Serial.println(F("  Use: SET_ROLE:PRIMARY or SET_ROLE:SECONDARY"));
            }
        }

        delay(10); // Small delay to prevent busy-looping
    }
}

// =============================================================================
// SAFE MOTOR SHUTDOWN
// =============================================================================

/**
 * @brief Centralized safe motor shutdown sequence
 *
 * Called from safety shutdown handler and other stop paths.
 * Order of operations is critical for safety:
 * 1. Stop therapy engine (prevents new motor activations from being generated)
 * 2. Clear deferred queue (prevents queued activations)
 * 3. Clear activation queue (prevents scheduled macrocycle events)
 * 4. Emergency stop all motors (final safety net)
 */
void safeMotorShutdown(SessionEndReason reason)
{
    // 1. Stop therapy engine FIRST - prevents new motor activations.
    // Only the first stop of a session records its reason, so callers pass it here.
    therapy.stop(reason);

    // 2. Clear deferred work queue
    deferredQueue.clear();

    // 3. Clear activation queue (macrocycle scheduled events)
    activationQueue.clear();

    // 4. Emergency stop all motors
    haptic.emergencyStop();
}

/**
 * @brief PRIMARY ends the session on both gloves (loop-context only).
 *        loop()'s session-ended check makes the state machine transitions.
 */
void stopSessionFromPrimary(SessionEndReason reason)
{
    // Gives SECONDARY a chance to stop gracefully if BLE is still connected
    if (ble.isSecondaryConnected())
    {
        char buffer[64];
        SyncCommand cmd = SyncCommand::createStopSession(g_sequenceGenerator.next());
        if (cmd.serialize(buffer, sizeof(buffer)))
        {
            ble.sendToSecondary(buffer);
            Serial.println(F("[SYNC] Sent STOP_SESSION"));
        }
    }
    safeMotorShutdown(reason);
}

// Both gloves must be able to finish a 2-hour session (BATTERY_LOW_VOLTAGE).
// A glove with no reading yet doesn't block.
bool batteryAllowsSession()
{
    if (g_battery.level != BatteryLevel::NORMAL)
    {
        return false;
    }
    return !(deviceRole == DeviceRole::PRIMARY && ble.isSecondaryConnected() &&
             g_secondaryBatteryLevel != BatteryLevel::NORMAL);
}

const char *gloveErrorReply()
{
    if (g_hardwareFault)
    {
        return deviceRole == DeviceRole::PRIMARY ? "Primary glove error" : "Secondary glove error";
    }
    if (deviceRole == DeviceRole::PRIMARY && ble.isSecondaryConnected() && g_secondaryFault)
    {
        return "Secondary glove error";
    }
    return nullptr;
}

// This glove's boot motor check as comma-separated tokens
static void formatOwnMotorChecks(char *out, size_t len)
{
    MotorCheck checks[MAX_ACTUATORS];
    for (uint8_t f = 0; f < MAX_ACTUATORS; f++)
    {
        checks[f] = haptic.getMotorCheck(f);
    }
    formatMotorChecks(checks, MAX_ACTUATORS, out, len);
}

// INFO MOTP (false) / MOTS (true); nullptr until the SECONDARY reports.
// Runs from loop() only (menu commands are deferred), so the static
// buffers are never shared between calls in flight.
const char *motorCheckReply(bool secondary)
{
    if (!secondary)
    {
        static char own[MOTOR_CHECKS_BUFFER_SIZE];
        formatOwnMotorChecks(own, sizeof(own));
        return own;
    }
    static char copy[MOTOR_CHECKS_BUFFER_SIZE];
    {
        PLATFORM_CRITICAL_ENTER();
        memcpy(copy, g_secondaryMotorChecks, sizeof(copy));
        PLATFORM_CRITICAL_EXIT();
    }
    return copy[0] != '\0' ? copy : nullptr;
}

#if defined(BOARD_PENTABUZZER_ESP32S3)
// SECONDARY -> PRIMARY: this glove's boot motor check, for the app (INFO MOTS).
// No I2C, so it's safe from the BLE connect callback.
static void sendMotorStatusToPrimary()
{
    char tokens[MOTOR_CHECKS_BUFFER_SIZE];
    formatOwnMotorChecks(tokens, sizeof(tokens));
    char message[sizeof("MOTOR_STATUS:") + MOTOR_CHECKS_BUFFER_SIZE];
    snprintf(message, sizeof(message), "MOTOR_STATUS:%s", tokens);
    ble.sendToPrimary(message);
}
#endif

BatteryLevel batteryLevelOf(bool secondary)
{
    return secondary ? g_secondaryBatteryLevel : g_battery.level;
}

// Matches the FSM to the battery levels; runs every loop so no path into
// RUNNING (start, resume, phone reconnect) misses a low battery
void reconcileBatteryState()
{
    bool runningSession = therapy.isRunning() && !therapy.isTestMode();

    // PRIMARY ends the session when either glove is critical, never a bench TEST
    if (deviceRole == DeviceRole::PRIMARY && runningSession &&
        (g_battery.level == BatteryLevel::CRITICAL ||
         (ble.isSecondaryConnected() && g_secondaryBatteryLevel == BatteryLevel::CRITICAL)))
    {
        Serial.printf("[BATTERY] Critical (%s) - stopping therapy\n",
                      g_battery.level == BatteryLevel::CRITICAL ? "PRIMARY" : "SECONDARY");
        stopSessionFromPrimary(SessionEndReason::BATTERY);
    }

    TherapyState state = stateMachine.getCurrentState();
    if (g_battery.level == BatteryLevel::CRITICAL)
    {
        if (state != TherapyState::CRITICAL_BATTERY && !(therapy.isRunning() && therapy.isTestMode()))
        {
            stateMachine.transition(StateTrigger::BATTERY_CRITICAL);
        }
    }
    else if (state == TherapyState::CRITICAL_BATTERY)
    {
        stateMachine.transition(StateTrigger::BATTERY_OK);  // charged: -> IDLE
    }
    else if (g_battery.level == BatteryLevel::LOW_CHARGE && state == TherapyState::RUNNING)
    {
        stateMachine.transition(StateTrigger::BATTERY_WARNING);
    }
    else if (g_battery.level == BatteryLevel::NORMAL && state == TherapyState::LOW_BATTERY)
    {
        stateMachine.transition(StateTrigger::BATTERY_OK);
    }
}

// =============================================================================
// SETUP
// =============================================================================

void setup()
{
    // Before the serial wait below: a motor left on by a crash must not run through it
    power.cutDrivers();

    // v3: a boot with the power switch off stops here until the supply is cut
    power.holdWhileSwitchOff();

#if defined(BOARD_BLUEBUZZAH_NRF52)
    // Configure USB device descriptors (must be before Serial.begin).
    // The ESP32-S3 hardware USB-CDC has fixed descriptors, so this is nRF-only.
    TinyUSBDevice.setManufacturerDescriptor("BlueBuzzah Partners");
    TinyUSBDevice.setProductDescriptor("BlueBuzzah");
#endif

    // Initialize serial
    Serial.begin(115200);

#if USER_BUTTON_ENABLED
    // Configure USER button
    pinMode(USER_BUTTON_PIN, INPUT_PULLUP);
#endif

    // Wait for serial with timeout
    uint32_t serialWaitStart = millis();
    while (!Serial && (millis() - serialWaitStart < 3000))
    {
        delay(10);
    }

    // Early debug - print immediately after serial ready
    Serial.printf("\n[BOOT] Serial ready at millis=%lu\n", (unsigned long)millis());
    Serial.flush();

    // SP-C5 fix: Create safety shutdown semaphore (binary semaphore for ISR signaling)
    safetyShutdownSema = xSemaphoreCreateBinary();
    if (!safetyShutdownSema)
    {
        Serial.println(F("[WARN] Failed to create safety semaphore - operating without ISR protection"));
    }

    printBanner();

    // Enable the board power path FIRST (v3: GPIO1 enables the motor drivers
    // and mux and powers the LED rail; no-op on nRF)
    power.begin();

    // Initialize LED FIRST (needed for configuration feedback)
    Serial.println(F("\n--- LED Initialization ---"));
    if (led.begin())
    {
        led.setPattern(Colors::BLUE, LEDPattern::BLINK_CONNECT);
        Serial.println(F("LED: OK"));
    }

    // Initialize Profile Manager (needed for role determination)
    Serial.println(F("\n--- Profile Manager Initialization ---"));
    profiles.begin();
    Serial.printf("[PROFILE] Initialized with %d profiles\n", profiles.getProfileCount());
    therapy.loadLastSession();

    // Check if device has a configured role
    if (!profiles.hasStoredRole())
    {
        // Block and wait for role configuration via Serial
        waitForRoleConfiguration();
        // Note: waitForRoleConfiguration() never returns - it reboots after role is set
    }

    // Determine device role (from settings or button override)
    deviceRole = determineRole();
    Serial.printf("\n[ROLE] Device configured as: %s\n", deviceRoleToString(deviceRole));

    delay(500);

    // Initialize hardware
    Serial.println(F("\n--- Hardware Initialization ---"));
    hardwareReady = initializeHardware();

    if (hardwareReady)
    {
        setLed(Colors::CYAN, LEDPattern::BLINK_CONNECT);
        Serial.println(F("[SUCCESS] Hardware initialization complete"));
    }
    else
    {
        setLed(Colors::RED, LEDPattern::BLINK_SLOW);
        Serial.println(F("[WARNING] Some hardware initialization failed"));
    }

    // Initialize BLE
    Serial.println(F("\n--- BLE Initialization ---"));
    Serial.printf("[DEBUG] About to init BLE as %s\n", deviceRoleToString(deviceRole));
    Serial.flush();
    bleReady = initializeBLE();
    Serial.println(F("[DEBUG] BLE init returned"));
    Serial.flush();

    if (bleReady)
    {
        // Start in IDLE state with breathing blue LED
        setLed(Colors::BLUE, LEDPattern::BREATHE_SLOW);
        Serial.println(F("[SUCCESS] BLE initialization complete"));
    }
    else
    {
        setLed(Colors::RED, LEDPattern::BLINK_SLOW);
        Serial.println(F("[FAILURE] BLE initialization failed"));
    }

    // Initialize Therapy Engine
    Serial.println(F("\n--- Therapy Engine Initialization ---"));
    initializeTherapy();
    Serial.println(F("[SUCCESS] Therapy engine initialized"));

    // Initialize State Machine
    Serial.println(F("\n--- State Machine Initialization ---"));
    stateMachine.begin(TherapyState::IDLE);
    stateMachine.onStateChange(onStateChange);
    if (g_hardwareFault)
    {
        stateMachine.transition(StateTrigger::ERROR_OCCURRED);  // red slow blink until reboot
    }
    Serial.println(F("[SUCCESS] State machine initialized"));

    // Initialize Menu Controller
    Serial.println(F("\n--- Menu Controller Initialization ---"));
    menu.begin(&therapy, &battery, &haptic, &stateMachine, &profiles, &ble);
    menu.setDeviceInfo(deviceRole, FIRMWARE_VERSION, BLE_NAME);
    menu.setSendCallback(onMenuSendResponse);
    menu.setSendToSecondaryCallback(onMenuSendToSecondary);
    menu.setRestartCallback(restartAfterTxDrain);
    menu.setSessionStopCallback(stopSessionFromPhone);
    menu.setSyncReadyCallback(phoneStartSyncReady);
    menu.setBatteryGateCallback(batteryAllowsSession);
    menu.setGloveErrorCallback(gloveErrorReply);
    menu.setBatteryLevelCallback(batteryLevelOf);
#if defined(BOARD_PENTABUZZER_ESP32S3)
    menu.setMotorCheckCallback(motorCheckReply);  // v2 runs no boot motor check
#endif
    Serial.println(F("[SUCCESS] Menu controller initialized"));

    // Initialize Deferred Queue (for ISR-safe callback operations)
    deferredQueue.setExecutor(executeDeferredWork);
    Serial.println(F("[SUCCESS] Deferred queue initialized"));

    // NOTE: Activation queue is initialized later in Hardware Init section
    // after motor task is created (needs valid motorTaskHandle for notifications)

    // Initial battery reading
    Serial.println(F("\n--- Battery Status ---"));
#if BATTERY_SENSE_ENABLED
    BatteryStatus battStatus = battery.getStatus();
    Serial.printf("[BATTERY] %.2fV | %d%% | Status: %s\n",
                  battStatus.voltage, battStatus.percentage, battStatus.statusString());
#else
    // No VBat sense hardware on this board - never print made-up numbers
    // (a fake "4.20V | 100%" masked a miswired battery during bring-up)
    Serial.println(F("[BATTERY] No battery sense on this board"));
#endif
    if (power.usbPowerPresent())
    {
        // Motors run from VBat, not USB: without a charged battery any LRA
        // drive browns the DRV2605s out and therapy is silent
        Serial.println(F("[POWER] USB power detected - motors still require a charged battery"));
    }

    // Instructions
    Serial.println(F("\n+============================================================+"));
    if (deviceRole == DeviceRole::PRIMARY)
    {
        Serial.println(F("|  PRIMARY MODE - Advertising as 'BlueBuzzah'              |"));
        Serial.printf("|  Send 'TEST' via BLE to start %lu-second therapy test      |\n",
                      static_cast<unsigned long>(TEST_DURATION_SEC));
        Serial.println(F("|  Send 'STOP' via BLE to stop therapy                     |"));
        Serial.printf("|  PINGs every %lu/%lu/%lu ms (acquire/therapy/idle)         |\n",
                      static_cast<unsigned long>(SYNC_ACQUIRE_INTERVAL_MS),
                      static_cast<unsigned long>(SYNC_ACTIVE_INTERVAL_MS),
                      static_cast<unsigned long>(KEEPALIVE_INTERVAL_MS));
    }
    else
    {
        Serial.println(F("|  SECONDARY MODE - Scanning for 'BlueBuzzah'              |"));
        Serial.println(F("|  Will run MACROCYCLE batches from PRIMARY                  |"));
    }
    Serial.println(F("+============================================================+"));
    Serial.println(F("|  Status printed every 5 seconds                           |"));
    Serial.println(F("+============================================================+\n"));

    // DEBUG: Confirm setup() completes
    Serial.println(F("[DEBUG] setup() complete - entering loop()"));
    Serial.flush();

    // Last: setup() legitimately blocks longer than the 5s timeout
    platformEnableLoopWatchdog();

    // The Updater waits for this before sending settings
    Serial.println(F("[READY]"));
}

// =============================================================================
// LOOP
// =============================================================================

void loop()
{
    // SAFETY FIRST: Check for pending shutdown from BLE disconnect callback
    // Must be at VERY TOP before any motor operations to prevent post-disconnect buzz
    // SP-C5 fix: Use semaphore take (non-blocking) instead of volatile bool
    // Semaphore handles multiple signals correctly - each give results in a take
    if (safetyShutdownSema && xSemaphoreTake(safetyShutdownSema, 0) == pdTRUE)
    {
        // Drop staged macrocycle events not yet forwarded, so a STOP_SESSION
        // can't be undone by the forwarding below. Here, not in
        // safeMotorShutdown(): only the emergency path should discard staged
        // events, and this loop is the buffer's single consumer.
        StagedMotorEvent staged;
        while (motorEventBuffer.unstage(staged)) {}
        safeMotorShutdown();
        Serial.println(F("[SAFETY] Emergency motor shutdown complete"));
    }

    // Motor events (activations AND deactivations) handled by motor task
    // No polling needed - motor task uses FreeRTOS timing

    // Report late activations the motor task dropped (it never prints itself)
    static uint32_t lateDropsReported = 0;
    const uint32_t lateDrops = g_lateActivationsDropped.load(std::memory_order_relaxed);
    if (lateDrops != lateDropsReported) {
        Serial.printf("[MOTOR_TASK] Dropped %lu late activations\n",
                      static_cast<unsigned long>(lateDrops - lateDropsReported));
        lateDropsReported = lateDrops;
    }

    // Act on the MC_ACK stashed by the BLE task (PRIMARY)
    MacrocycleAckStash ack;
    {
        PLATFORM_CRITICAL_ENTER();
        ack = g_ackStash;
        g_ackStash.pending = false;
        PLATFORM_CRITICAL_EXIT();
    }
    if (!therapy.isRunning()) {
        g_consecutiveRejections = 0;
    }
    if (ack.pending) {
        const bool rejected = ack.status == MacrocycleAckStatus::REJECTED;
        // A bench TEST keeps playing on this glove when the SECONDARY refuses
        const bool skip = rejected ||
            (ack.status == MacrocycleAckStatus::REFUSED && !therapy.isTestMode());
        const char* verb = rejected ? "rejected" : "refused";
        if (skip && ack.seq != g_lastSentMacrocycleSeq) {
            Serial.printf("[WARN] SECONDARY %s seq=%lu too late to skip - it played on this glove only\n",
                          verb, static_cast<unsigned long>(ack.seq));
        } else if (skip) {
            activationQueue.clearActivations();
            if (static_cast<int64_t>(getMicros() - g_lastSentMacrocycleBaseUs) > 0) {
                Serial.printf("[WARN] SECONDARY %s seq=%lu after it started - dropping the rest of it\n",
                              verb, static_cast<unsigned long>(ack.seq));
            } else {
                Serial.printf("[MACROCYCLE] SECONDARY %s seq=%lu - skipping it on both gloves\n",
                              verb, static_cast<unsigned long>(ack.seq));
            }
        }

        // Refusals don't count: they end through the battery and fault paths
        if (ack.status == MacrocycleAckStatus::SCHEDULED) {
            g_consecutiveRejections = 0;
        } else if (rejected && g_consecutiveRejections < UINT8_MAX) {
            g_consecutiveRejections++;
        }

        if (ack.status == MacrocycleAckStatus::SCHEDULED &&
            ack.marginMs < MACROCYCLE_ACK_LOW_MARGIN_MS) {
            Serial.printf("[WARN] MC_ACK seq=%lu margin=%ldms\n",
                          static_cast<unsigned long>(ack.seq), static_cast<long>(ack.marginMs));
        }
        if (profiles.getDebugMode()) {
            Serial.printf("[MACROCYCLE] ACK seq=%lu status=%u margin=%ldms\n",
                          static_cast<unsigned long>(ack.seq), static_cast<unsigned>(ack.status),
                          static_cast<long>(ack.marginMs));
        }
    }

    // Nothing but skipped macrocycles (rejected, or never sent for lack of
    // clock sync) means no stimulation: end the session rather than let it
    // count silent time
    if (g_consecutiveRejections >= MACROCYCLE_REJECT_LIMIT && therapy.isRunning()) {
        g_consecutiveRejections = 0;
        Serial.printf("[ERROR] %u macrocycles in a row skipped - stopping therapy\n",
                      MACROCYCLE_REJECT_LIMIT);
        if (therapy.isTestMode()) {
            stopTherapyTest();
        } else {
            stopSessionFromPrimary(SessionEndReason::ERROR);
        }
    }

    // TP-1: Process staged motor events from BLE callbacks
    // Forward from lock-free staging buffer to mutex-protected activationQueue
    // Defensive check: only process if motor task is initialized
    if (motorTaskHandle != nullptr && motorEventBuffer.hasPending()) {
        bool isMacrocycleBatch = motorEventBuffer.isMacrocyclePending();

        uint8_t eventsForwarded = 0;
        StagedMotorEvent staged;
        while (motorEventBuffer.unstage(staged)) {
            // A new macrocycle replaces the previous one's activations (pending
            // turn-offs still run). Cleared when its
            // first event is unstaged: on dual-core ESP32 the loop can see a
            // half-staged batch, and clearing on the pending flag wiped the
            // events already forwarded.
            if (staged.isMacrocycleFirst) {
                activationQueue.clearActivations();
            }
            activationQueue.enqueue(staged.activateTimeUs, staged.finger, staged.amplitude,
                                   staged.durationMs, staged.frequencyHz);
            eventsForwarded++;

            // If this was the last event in a macrocycle, start scheduling
            if (staged.isMacrocycleLast) {
                activationQueue.scheduleNext();
                if (profiles.getDebugMode()) {
                    Serial.printf("[MACROCYCLE] Forwarded %u events, scheduling started\n",
                                  eventsForwarded);
                }
            }
        }

        // For single ACTIVATE events (not macrocycle), log if debug enabled
        if (!isMacrocycleBatch && eventsForwarded > 0 && profiles.getDebugMode()) {
            Serial.printf("[ACTIVATE] Forwarded %u event(s) from staging buffer\n",
                          eventsForwarded);
        }
    }

    // Process deferred work queue (haptic operations from BLE callbacks)
    deferredQueue.processOne();

    // Execute one menu command deferred off the 3KB Bluefruit callback task
    processPendingMenuCommand();

    // Save the summary of a session that just ended (flash is loop-context only)
    therapy.persistLastSession();

    // Process SECONDARY battery response in main loop context (thread-safe)
    menu.checkSecondaryBatteryResponse();

    // Check for SECONDARY battery response timeout (non-blocking)
    menu.checkSecondaryBatteryTimeout();

    // Deactivate an expired calibration buzz (non-blocking)
    menu.updateCalibrationBuzz();

    uint32_t now = millis();

    // Check for pending PTP-scheduled flash (SECONDARY only)
    // This is the non-blocking replacement for the old delayMicroseconds() approach
    if (g_pendingFlashActive)
    {
        uint64_t nowUs = getMicros();
        // Use atomic read to prevent torn reads on 32-bit ARM
        if (nowUs >= atomicRead64(&g_pendingFlashTime))
        {
            g_pendingFlashActive = false;
            triggerDebugFlash();
        }
    }

    // Debug flash restoration check
    if (debugFlashActive && now >= debugFlashEndTime)
    {
        debugFlashActive = false;
        led.setPattern(savedLedColor, savedLedPattern);
    }

    // Update LED pattern animation
    led.update();

    // Power-switch shutdown request (v3 only; no-op on nRF)
    if (power.powerOffRequested())
    {
        safeMotorShutdown(SessionEndReason::POWER_OFF);
        therapy.persistLastSession();
        power.enterDeepSleep(led);
    }

    // Process BLE events (includes non-blocking TX queue)
    ble.update();

    // Handle PHY change detection (SECONDARY only)
    // When PHY upgrades from 1M to 2M, RTT changes significantly - reset statistics
    if (g_phyChangeDetected)
    {
        g_phyChangeDetected = false;
        uint8_t newPhy = g_newPhy;

        const char* phyStr = (newPhy == 2) ? "2M" : (newPhy == 1) ? "1M" : "Coded";
        Serial.printf("[BLE] PHY changed to %s - resetting RTT statistics\n", phyStr);

        syncProtocol.resetLatency();

        // Reset clock sync if few samples collected during PHY transition
        // (samples before and after PHY change have inconsistent RTT)
        if (syncProtocol.getOffsetSampleCount() > 0 &&
            syncProtocol.getOffsetSampleCount() < SYNC_MIN_VALID_SAMPLES)
        {
            syncProtocol.resetClockSync();
            Serial.println(F("[SYNC] Clock sync reset due to PHY transition"));
        }
    }

    // Motor events handled by motor task - no polling needed

    // Process Serial commands (non-blocking accumulation - readStringUntil()
    // blocks up to 1s on partial input, which would blow the 70-150ms
    // macrocycle lead window mid-therapy)
    {
        static char serialBuf[96];
        static uint8_t serialLen = 0;
        static uint32_t serialLastRxMs = 0;

        // Discard stale partial input: a line whose terminator never arrived
        // (wrong terminal line-ending setting, dropped byte) would otherwise
        // sit in the buffer forever and concatenate with the next command
        if (serialLen > 0 && millis() - serialLastRxMs > 2000)
        {
            serialBuf[serialLen] = '\0';
            Serial.printf("[SERIAL] Discarding stale partial input: '%s' (no line ending received)\n",
                          serialBuf);
            serialLen = 0;
        }

        while (Serial.available())
        {
            char c = static_cast<char>(Serial.read());
            serialLastRxMs = millis();
            if (c == '\n' || c == '\r')
            {
                if (serialLen > 0)
                {
                    serialBuf[serialLen] = '\0';
                    serialLen = 0;
                    Serial.printf("[SERIAL] Command: %s\n", serialBuf);
                    handleSerialCommand(serialBuf);
                }
            }
            else if (serialLen < sizeof(serialBuf) - 1)
            {
                serialBuf[serialLen++] = c;
            }
            else
            {
                serialLen = 0;  // Overflow - discard the line
            }
        }
    }

    // Update therapy engine (both roles - PRIMARY generates patterns for sync,
    // SECONDARY needs this for standalone hardware tests)
    therapy.update();

    // A macrocycle queued by therapy.update() goes out now rather than after
    // the next iteration's deferred work, menu commands and LED updates -
    // that wait came straight out of its lead time
    ble.processPeerTx();

    // Detect when therapy session ends (for resuming scanning on SECONDARY)
    bool isTherapyRunning = therapy.isRunning();
    if (wasTherapyRunning && !isTherapyRunning)
    {
        // Therapy just stopped - show appropriate message based on session type
        Serial.println(F("\n+============================================================+"));
        if (therapy.isTestMode())
        {
            Serial.println(F("|  TEST COMPLETE                                             |"));
        }
        else
        {
            Serial.println(F("|  THERAPY SESSION COMPLETE                                  |"));
        }
        Serial.println(F("+============================================================+\n"));

        // Drop the queued macrocycle and stop the SECONDARY too. After a stop
        // that already did this, the second STOP_SESSION finds nothing to stop,
        // and the engine keeps the first stop's reason.
        if (deviceRole == DeviceRole::PRIMARY)
        {
            stopSessionFromPrimary(SessionEndReason::COMPLETED);
        }
        else
        {
            safeMotorShutdown();
        }
        stateMachine.transition(StateTrigger::STOP_SESSION);
        stateMachine.transition(StateTrigger::STOPPED);

        // Resume scanning on SECONDARY after standalone test
        if (deviceRole == DeviceRole::SECONDARY && !ble.isPrimaryConnected())
        {
            Serial.println(F("[SECONDARY] Resuming scanning..."));
            ble.setScannerAutoRestart(true); // Re-enable health check
            ble.startScanning(BLE_NAME);
        }
    }
    wasTherapyRunning = isTherapyRunning;

    // ---- Peer-link state reconciliation (loop context) ----
    // All transitions here (and their LED/Serial side effects) run in loop context,
    // NOT the BLE host task, so they never inflate a PING/PONG PTP sample.
    //
    // Liveness is judged by recent app-level keepalive traffic, NOT ble.isXConnected():
    // during an app-level PRIMARY hang the BLE link-layer keeps ticking, so isConnected
    // stays true. Gating on it would let a demoted-to-IDLE hang be re-promoted to READY
    // and mask the failure. peerAlive (traffic within the timeout) is the honest signal;
    // it also makes the demote and promote branches mutually exclusive.
    {
        uint32_t lastPeerKA = (deviceRole == DeviceRole::SECONDARY)
                                  ? lastKeepaliveReceived : lastSecondaryKeepalive;
        bool peerAlive = (lastPeerKA != 0) &&
                         (millis() - lastPeerKA < KEEPALIVE_TIMEOUT_MS);
        TherapyState fsmState = stateMachine.getCurrentState();

        if (fsmState == TherapyState::CONNECTION_LOST)
        {
            if (peerAlive)
            {
                // Spurious loss: a keepalive gap tripped CONNECTION_LOST but the link
                // never dropped and traffic has resumed. Recover to match the PRIMARY
                // instead of sitting purple until the demote below.
                if (deviceRole == DeviceRole::SECONDARY && ble.isScanning())
                {
                    // handleKeepaliveTimeout() restarted scanning on the false timeout;
                    // stop it now that we're staying connected (avoids scan-vs-sync
                    // radio contention during the fragile period).
                    ble.stopScanning();
                }
                Serial.println(F("[RECOVERY] Peer traffic resumed on live link - leaving CONNECTION_LOST"));
                stateMachine.transition(StateTrigger::CONNECTED);           // -> READY
                // Recent macrocycles mean a session is active: follow the PRIMARY.
                bool therapyData = (g_lastMacrocycleReceivedMs != 0) &&
                                   (millis() - g_lastMacrocycleReceivedMs < MACROCYCLE_ACTIVE_WINDOW_MS);
                if (deviceRole == DeviceRole::SECONDARY && therapyData)
                {
                    stateMachine.transition(StateTrigger::START_SESSION);  // -> RUNNING
                }
            }
            else if (millis() - g_connectionLostAt >= CONNECTION_LOST_TIMEOUT_MS)
            {
                // Genuine loss: no peer traffic within the window. Demote to IDLE and
                // stay there — peerAlive is false, so the promotion below won't run.
                Serial.println(F("[RECOVERY] No peer traffic within timeout - returning to IDLE"));
                stateMachine.transition(StateTrigger::RECONNECT_FAILED);   // -> IDLE
            }
        }
        else if (fsmState == TherapyState::IDLE && peerAlive)
        {
            // After a session stops the FSM lands in IDLE (blue breathe); promote to
            // READY (solid green) while the pair is alive. Gated on peerAlive (not
            // isConnected) so a hung peer demoted to IDLE is not falsely re-promoted.
            // CONNECTED is a no-op from any non-IDLE state.
            stateMachine.transition(StateTrigger::CONNECTED);              // -> READY
        }
    }

    // SECONDARY: Check for keepalive timeout during active connection
    if (deviceRole == DeviceRole::SECONDARY && ble.isPrimaryConnected())
    {
        // Snapshot before millis(): the operand order of an inline
        // millis() - lastKeepaliveReceived is unspecified, and a BLE-task
        // update between the two reads underflowed into a false timeout
        uint32_t lastKA = lastKeepaliveReceived;
        if (lastKA > 0 && (millis() - lastKA > KEEPALIVE_TIMEOUT_MS))
        {
            handleKeepaliveTimeout();
        }
    }

    // PRIMARY: Check for SECONDARY keepalive timeout during therapy
    // This detects SECONDARY power-off faster than BLE supervision timeout (~4s)
    if (deviceRole == DeviceRole::PRIMARY && ble.isSecondaryConnected() && therapy.isRunning())
    {
        uint32_t lastKA = lastSecondaryKeepalive;  // Read volatile once
        uint32_t nowMs = millis();
        uint32_t elapsed = nowMs - lastKA;
        if (lastKA > 0 && elapsed > PRIMARY_KEEPALIVE_TIMEOUT_MS)
        {
            Serial.printf("[WARN] SECONDARY keepalive timeout - stopping therapy (lastKA=%lu, now=%lu, elapsed=%lu)\n",
                          (unsigned long)lastKA, (unsigned long)nowMs, (unsigned long)elapsed);

            stopSessionFromPrimary(SessionEndReason::CONNECTION_LOST);
            lastSecondaryKeepalive = 0; // Reset to prevent repeated triggers
        }
    }

    // PRIMARY: Check boot window for auto-start therapy
    // SP-H1 fix: Capture bootWindowStart once atomically before comparison
    // This prevents race where callback updates it between read and arithmetic
    if (deviceRole == DeviceRole::PRIMARY && bootWindowActive && !autoStartTriggered)
    {
        uint32_t startSnapshot = bootWindowStart;  // SP-H1: Capture volatile once
        uint32_t currentTime = millis();
        uint32_t elapsed = currentTime - startSnapshot;

        if (elapsed >= STARTUP_WINDOW_MS)
        {
            // Boot window expired without phone connecting
            if (ble.isSecondaryConnected() && !ble.isPhoneConnected())
            {
                Serial.printf("[BOOT] 30s window expired (now=%lu, start=%lu, elapsed=%lu) - auto-starting therapy\n",
                              (unsigned long)currentTime, (unsigned long)startSnapshot, (unsigned long)elapsed);
                bootWindowActive = false;
                autoStartTriggered = true;
                autoStartTherapy();
            }
            else
            {
                // SECONDARY disconnected during window, cancel
                Serial.printf("[BOOT] Window expired but SECONDARY not connected (now=%lu, start=%lu)\n",
                              (unsigned long)currentTime, (unsigned long)startSnapshot);
                bootWindowActive = false;
            }
        }
    }

    // Check for scheduled auto-start retry (sync wasn't valid on first attempt)
    if (autoStartScheduled && millis() >= autoStartTime)
    {
        autoStartScheduled = false;
        autoStartTherapy();
    }

    // Periodic latency metrics reporting (when enabled and therapy running)
    static uint32_t lastLatencyReport = 0;
    if (latencyMetrics.enabled && therapy.isRunning())
    {
        if (now - lastLatencyReport >= LATENCY_REPORT_INTERVAL_MS)
        {
            lastLatencyReport = now;
            latencyMetrics.printReport();
        }
    }

    // Check connection state changes
    bool isConnected = (deviceRole == DeviceRole::PRIMARY) ? ble.isSecondaryConnected() : ble.isPrimaryConnected();

    if (isConnected != wasConnected)
    {
        wasConnected = isConnected;
        // LED is handled by state machine - just log the change
        Serial.println(isConnected ? F("[STATE] Connected!") : F("[STATE] Disconnected"));
    }

    // HFXO watchdog: the SoftDevice HFCLK request is a single shared flag and
    // TinyUSB releases it on USB suspend - re-assert so TIMER4 stays accurate
    static uint32_t lastClockCheck = 0;
    if (now - lastClockCheck >= 1000)
    {
        lastClockCheck = now;
        hiresClockEnsureHfclk();
    }

    static_assert(SYNC_ACQUIRE_INTERVAL_MS * 1000 > SYNC_RTT_QUALITY_THRESHOLD_US,
                  "An acceptable PONG must arrive before the next PING overwrites T1");
    // Unified keepalive + clock sync (PRIMARY only). ~14Hz until sync is
    // valid, so a session can start promptly after the gloves connect; 4Hz
    // during therapy for tighter drift tracking and more samples for the
    // quality gates; 1Hz idle. More PINGs only strengthens keepalive
    // semantics (timeouts unchanged).
    uint32_t pingIntervalMs = therapy.isRunning() ? SYNC_ACTIVE_INTERVAL_MS : KEEPALIVE_INTERVAL_MS;
    if (!syncProtocol.isClockSyncValid() || syncProtocol.isWarmStartMode())
    {
        pingIntervalMs = SYNC_ACQUIRE_INTERVAL_MS;
    }
    if (deviceRole == DeviceRole::PRIMARY &&
        isConnected &&
        (now - lastKeepalive >= pingIntervalMs))
    {
        lastKeepalive = now;
        sendPing();
    }

    // Print status every 5 seconds
    if (now - lastStatusPrint >= 5000)
    {
        lastStatusPrint = now;
        printStatus();
    }

#if BATTERY_SENSE_ENABLED
    // Check battery every 60 seconds, between pulses: an LRA pulse sags VBat
    // by hundreds of mV, enough to read a healthy pack as critical
    if ((g_batteryCheckNow || now - lastBatteryCheck >= BATTERY_CHECK_INTERVAL_MS) && !haptic.anyMotorActive())
    {
        g_batteryCheckNow = false;
        lastBatteryCheck = now;

        // Repeat the on-connect fault report, in case that send was dropped
        if (g_hardwareFault && deviceRole == DeviceRole::SECONDARY && ble.isPrimaryConnected())
        {
            ble.sendToPrimary("GLOVE_ERROR");
        }
#if defined(BOARD_PENTABUZZER_ESP32S3)
        // Same for the motor check, which is a warning, not a fault
        if (deviceRole == DeviceRole::SECONDARY && ble.isPrimaryConnected())
        {
            sendMotorStatusToPrimary();
        }
#endif
        BatteryStatus status = battery.getStatus();
        Serial.printf("[BATTERY] %.2fV | %d%% | Status: %s\n",
                      status.voltage, status.percentage, status.statusString());

        // Skip a reading a pulse may have sagged (one that started mid-sample).
        // The tracker ignores 0 V (no reading yet) and confirms low and critical.
        if (!haptic.anyMotorActive())
        {
            if (status.voltage > 0.0f)
            {
                g_trustedBatteryVoltage = status.voltage;
            }
            BatteryLevel previous = g_battery.level;
            g_battery.update(status.voltage);
            if (g_battery.confirming())
            {
                lastBatteryCheck = now - (BATTERY_CHECK_INTERVAL_MS - BATTERY_CONFIRM_RECHECK_MS);
            }
            if (g_battery.level != previous)
            {
                Serial.printf("[BATTERY] Level: %s\n", g_battery.level == BatteryLevel::CRITICAL     ? "CRITICAL"
                                                       : g_battery.level == BatteryLevel::LOW_CHARGE ? "LOW"
                                                                                                     : "OK");
                applyLed();
            }

            // SECONDARY pushes each trusted reading with its level (|level after the
            // volts): the PRIMARY gates starts on it and ends the session at critical
            if (deviceRole == DeviceRole::SECONDARY && ble.isPrimaryConnected() && status.voltage > 0.0f)
            {
                char response[32];
                snprintf(response, sizeof(response), "BATRESPONSE:%.2f|%u", status.voltage,
                         (unsigned)g_battery.level);
                ble.sendToPrimary(response);
            }
        }
        else
        {
            // A pulse cut the reading short: try again soon rather than in 60s, so
            // a pending low/critical confirmation (or the on-connect push) isn't a minute late
            lastBatteryCheck = now - (BATTERY_CHECK_INTERVAL_MS - BATTERY_CONFIRM_RECHECK_MS);
        }
    }

    reconcileBatteryState();
#endif

    // A SECONDARY that comes back mid-session with a hardware fault plays
    // nothing: end the session rather than run one-handed
    if (g_secondaryFault && deviceRole == DeviceRole::PRIMARY && ble.isSecondaryConnected() &&
        therapy.isRunning() && !therapy.isTestMode())
    {
        Serial.println(F("[ERROR] SECONDARY hardware fault - stopping therapy"));
        stopSessionFromPrimary(SessionEndReason::ERROR);
    }

    // Yield to BLE stack (non-blocking - allows SoftDevice processing)
    yield();
}

// =============================================================================
// INITIALIZATION FUNCTIONS
// =============================================================================

void printBanner()
{
    Serial.println(F("\n"));
    Serial.println(F("+============================================================+"));
    Serial.println(F("|                  BlueBuzzah Firmware                       |"));
    Serial.println(F("+============================================================+"));
    Serial.printf("|  Firmware: %-47s |\n", FIRMWARE_VERSION);
#if defined(BOARD_BLUEBUZZAH_NRF52)
    Serial.println(F("|  Platform: Adafruit Feather nRF52840 Express              |"));
#else
    Serial.println(F("|  Platform: BlueBuzzah v3 (ESP32-S3-WROOM-1U-N8R8)          |"));
#endif
    Serial.println(F("+============================================================+"));
}

DeviceRole determineRole()
{
#if USER_BUTTON_ENABLED
    // Check if USER button is held (active LOW)
    // Button held = SECONDARY mode (emergency override)
    if (digitalRead(USER_BUTTON_PIN) == LOW)
    {
        Serial.println(F("[INFO] USER button held - forcing SECONDARY mode"));
        delay(500); // Debounce
        return DeviceRole::SECONDARY;
    }
#endif

    // Check if role was loaded from SETTINGS_FILE
    if (profiles.hasStoredRole())
    {
        Serial.println(F("[INFO] Using role from " SETTINGS_FILE));
        return profiles.getDeviceRole();
    }

    // Default to PRIMARY if no settings found
    Serial.println(F("[INFO] No role in settings - defaulting to PRIMARY"));
    return DeviceRole::PRIMARY;
}

#if defined(BOARD_PENTABUZZER_ESP32S3)
/**
 * @brief Feed the boot motor check into pattern generation (once, at boot)
 *
 * Sessions always play index to pinky, whatever the check found: it can
 * misreport a working motor, so it only warns. The thumb is added on boards
 * that have one only when the check found it, since 4-motor v3 gloves leave
 * that port empty. PRIMARY is the source of truth: those physical indices
 * reach SECONDARY inside macrocycle events, so both gloves use the same set.
 */
static void applyMotorPresenceToTherapy()
{
    const bool thumb = MAX_ACTUATORS > MOTOR_CHECK_BASE_FINGERS &&
                       haptic.getMotorCheck(FINGER_THUMB) == MotorCheck::OK;
    const uint8_t count = therapyFingerCount(thumb);
    uint8_t fingers[MAX_ACTUATORS];
    for (uint8_t f = 0; f < count; f++)
    {
        fingers[f] = f;
    }
    therapy.setActiveFingers(fingers, count);
    if (MAX_ACTUATORS > MOTOR_CHECK_BASE_FINGERS)
    {
        Serial.println(thumb ? F("[THERAPY] Patterns use index to pinky plus thumb")
                             : F("[THERAPY] Patterns use index to pinky (no thumb found)"));
    }
}
#endif // BOARD_PENTABUZZER_ESP32S3

bool initializeHardware()
{
    bool success = true;

#if SYNC_DEBUG_GPIO_ENABLED
    pinMode(SYNC_DEBUG_GPIO_PIN, OUTPUT);
    digitalWrite(SYNC_DEBUG_GPIO_PIN, LOW);
#endif

    // Initialize haptic controller
    Serial.println(F("\nInitializing Haptic Controller..."));
    if (!haptic.begin())
    {
        Serial.println(F("[ERROR] Haptic controller initialization failed"));
        success = false;
        g_hardwareFault = true;
    }
    else
    {
        // Safety: Immediately stop all motors in case they were left on from previous session
        haptic.emergencyStop();

        Serial.printf("Haptic Controller: %d/%d fingers enabled\n",
                      haptic.getEnabledCount(), MAX_ACTUATORS);

#if defined(BOARD_PENTABUZZER_ESP32S3)
        // Boot QA: detect unpopulated motor ports (each port is buzzed for
        // ~0.15s and a motor shows as a dip in the supply reading). NOTE:
        // needs battery power; a USB-only boot resets the drivers and the
        // check is skipped, but motors can't run then anyway.
        // A warning only, never a fault: the supply dip is an indirect sign
        // of a motor. The per-port result goes to the app (INFO MOTP/MOTS)
        // and decides only whether the thumb plays.
        // Warns by the per-finger rule the app shares (isMotorCheckProblem):
        // index to pinky OPEN or NODRIVER, or the thumb NODRIVER. An empty
        // thumb port (4-motor glove) and UNKNOWN never warn.
        // v3 only: the supply-dip threshold is bench-measured on this
        // board. On nRF v2 gloves the probe stays available via the
        // MOTOR_PRESENT serial command but never runs automatically at boot.
        uint8_t motorsPresent = haptic.probeMotorPresence();
        MotorCheck checks[MAX_ACTUATORS];
        for (uint8_t f = 0; f < MAX_ACTUATORS; f++)
        {
            checks[f] = haptic.getMotorCheck(f);
        }
        if (haptic.lastProbeSupplyDipped())
        {
            // USB-only bench boot: the probe drive browned the chips out, so the
            // verdicts are garbage. Don't alarm on healthy hardware.
            Serial.println(F("[WARN] Motor check skipped: supply dipped during probe (USB-only power?)"));
        }
        else if (countMotorCheckProblems(checks, MAX_ACTUATORS) > 0)
        {
            Serial.printf("[WARN] Motor check: %u/%u motors responded - check JST connections\n",
                          motorsPresent, MAX_ACTUATORS);
            // Double-blink red long enough to be seen before connection
            // status colors take over the LED. Held, not waited out: boot
            // goes on, so [READY] isn't 5 s late on a glove with a motor
            // unplugged.
            holdLed(Colors::RED, LEDPattern::DOUBLE_BLINK, 5000);
        }
        applyMotorPresenceToTherapy();
#endif // BOARD_PENTABUZZER_ESP32S3

        // Create high-priority motor task for preemptive activations
        // Priority 4 (HIGHEST) ensures motor timing isn't blocked by Serial/BLE
        // Stack depth units differ per FreeRTOS port: WORDS on the nRF52 core
        // (512 words = 2KB, increased from 256 to prevent stack overflow during
        // BLE initialization), BYTES on ESP-IDF (4KB for headroom).
#if defined(BOARD_PENTABUZZER_ESP32S3)
        constexpr uint32_t MOTOR_TASK_STACK = 4096;  // bytes (ESP-IDF units)
#else
        constexpr uint32_t MOTOR_TASK_STACK = 512;   // words = 2KB (nRF52 core units)
#endif
        BaseType_t taskCreated = xTaskCreate(
            motorTask,           // Task function
            "Motor",             // Name (for debugging)
            MOTOR_TASK_STACK,    // Stack size (per-port units, see above)
            nullptr,             // Parameters
            TASK_PRIO_HIGHEST,   // Priority 4 - preempts main loop
            &motorTaskHandle     // Handle
        );

        if (taskCreated == pdPASS && motorTaskHandle != nullptr) {
            // Set motor task handle for queue notifications
            activationQueue.begin(&haptic, motorTaskHandle);
            // TP-4: Release motor task to run now that queue is initialized
            xTaskNotifyGive(motorTaskHandle);
            Serial.println(F("[SUCCESS] Motor task created and released at Priority 4 (FreeRTOS timing)"));
        } else {
            Serial.println(F("[ERROR] Motor task creation failed - motors will not function"));
            g_hardwareFault = true;
        }
    }

    // Initialize battery monitor
    Serial.println(F("\nInitializing Battery Monitor..."));
    battery.attachHaptic(&haptic);  // VBat voltmeter on boards without battery ADC
    if (!battery.begin())
    {
        Serial.println(F("[ERROR] Battery monitor initialization failed"));
        success = false;
    }
    else
    {
        Serial.println(F("Battery Monitor: OK"));
    }

    return success;
}

bool initializeBLE()
{
    // Set up BLE callbacks
    ble.setConnectCallback(onBLEConnect);
    ble.setDisconnectCallback(onBLEDisconnect);
    ble.setMessageCallback(onBLEMessage);
    ble.setTxStampCallback(onTxStamped);

    // Initialize BLE with appropriate role
    if (!ble.begin(deviceRole, BLE_NAME))
    {
        Serial.println(F("[ERROR] BLE begin() failed"));
        return false;
    }

    // Start the 1MHz hardware timebase now that the SoftDevice is enabled.
    // Must happen before any connection/sync traffic (getMicros() re-seeds
    // its epoch on the source switch).
    if (hiresClockBegin())
    {
        Serial.println(F("[CLOCK] 1MHz hardware timebase active (TIMER4 + HFXO)"));
    }
    else
    {
        Serial.println(F("[CLOCK] WARNING: hardware timebase unavailable - falling back to tick clock (~1ms resolution)"));
    }

#if SYNC_ANCHOR_TIMESTAMPING_ENABLED
    if (radioAnchorBegin())
    {
        Serial.println(F("[SYNC] Radio-anchor timestamping active"));
    }
    else
    {
        Serial.println(F("[SYNC] WARNING: radio-anchor init failed - PTP-only sync"));
    }
#endif

#if defined(BOARD_BLUEBUZZAH_NRF52)
    // Register the SoftDevice event callback (both roles). Required: it returns
    // BLEManager's TX credits, without which every link stops sending after
    // 8 packets. Also detects 1M -> 2M PHY upgrades so we can reset RTT
    // statistics (PRIMARY also uses RTT for adaptive lead time calculation).
    Bluefruit.setEventCallback(onBLEEvent);
    Serial.println(F("[BLE] SoftDevice event callback registered"));
#endif

    // Start scanning for SECONDARY role
    // Note: PRIMARY advertising is started in setupAdvertising() during ble.begin()
    if (deviceRole == DeviceRole::SECONDARY)
    {
        if (!ble.startScanning(BLE_NAME))
        {
            Serial.println(F("[ERROR] Failed to start scanning"));
            return false;
        }
        Serial.println(F("[BLE] Scanning started"));
    }

    return true;
}

bool initializeTherapy()
{
    therapy.setActivateCallback(onActivate);
    therapy.setDeactivateCallback(onDeactivate);
    therapy.setCycleCompleteCallback(onCycleComplete);

    // Set scheduling callbacks for FreeRTOS motor task. These are the engine's
    // only route to the motors, and both roles need them for standalone tests.
    therapy.setSchedulingCallbacks(onScheduleActivation, onStartScheduling, onIsSchedulingComplete);
    // Set macrocycle start callback to recover any DRV2605 that reset
    therapy.setMacrocycleStartCallback(onMacrocycleStart);

    // Set BLE sync callback (PRIMARY only - sends commands to SECONDARY)
    if (deviceRole == DeviceRole::PRIMARY)
    {
        therapy.setSendMacrocycleCallback(onSendMacrocycle);
        // Set adaptive lead time callback for RTT-based scheduling
        therapy.setGetLeadTimeCallback(onGetLeadTime);
    }
    return true;
}

// =============================================================================
// BLE EVENT HANDLERS
// =============================================================================

void printStatus()
{
    Serial.println(F("------------------------------------------------------------"));

    // Line 1: Role and State
    Serial.printf("[STATUS] Role: %s | State: %s\n",
                  deviceRoleToString(deviceRole),
                  therapyStateToString(stateMachine.getCurrentState()));

    // Line 2: BLE activity and connections
    if (deviceRole == DeviceRole::PRIMARY)
    {
        Serial.printf("[BLE] Advertising: %s | Connections: %d\n",
                      ble.isAdvertising() ? "YES" : "NO",
                      ble.getConnectionCount());
        Serial.printf("[CONN] SECONDARY: %s | Phone: %s\n",
                      ble.isSecondaryConnected() ? "Connected" : "Waiting...",
                      ble.isPhoneConnected() ? "Connected" : "Waiting...");
    }
    else
    {
        // SECONDARY mode
        Serial.printf("[BLE] Scanning: %s | Connections: %d\n",
                      ble.isScanning() ? "YES" : "NO",
                      ble.getConnectionCount());

        if (ble.isPrimaryConnected())
        {
            uint32_t timeSinceHB = millis() - lastKeepaliveReceived;
            Serial.printf("[CONN] PRIMARY: Connected | Last HB: %lums ago\n", timeSinceHB);
        }
        else
        {
            Serial.println(F("[CONN] PRIMARY: Searching..."));
        }
    }

    Serial.println(F("------------------------------------------------------------"));
}

// =============================================================================
// BLE CALLBACKS
// =============================================================================

void onBLEConnect(uint16_t connHandle, ConnectionType type)
{
    const char *typeStr = "UNKNOWN";
    switch (type)
    {
    case ConnectionType::UNKNOWN:
        typeStr = "UNKNOWN";
        break;
    case ConnectionType::PHONE:
        typeStr = "PHONE";
        break;
    case ConnectionType::SECONDARY:
        typeStr = "SECONDARY";
        break;
    case ConnectionType::PRIMARY:
        typeStr = "PRIMARY";
        break;
    default:
        break;
    }

    Serial.printf("[CONNECT] Handle: %d, Type: %s\n", connHandle, typeStr);

    // If SECONDARY device connected to PRIMARY, send identification
    // Note: SECONDARY has no warm-start logic because it doesn't maintain sync state.
    // SECONDARY receives clock offset from PRIMARY in every MACROCYCLE message, so it
    // simply waits for the next MACROCYCLE after reconnection.
    if (deviceRole == DeviceRole::SECONDARY && type == ConnectionType::PRIMARY)
    {
        Serial.println(F("[SECONDARY] Sending IDENTIFY:SECONDARY to PRIMARY"));
        ble.sendToPrimary("IDENTIFY:SECONDARY");
        if (g_hardwareFault)
        {
            ble.sendToPrimary("GLOVE_ERROR");  // the PRIMARY refuses starts while linked to us
        }
#if defined(BOARD_PENTABUZZER_ESP32S3)
        sendMotorStatusToPrimary();  // for the app's INFO MOTS
#endif
        // Start keepalive timeout tracking
        lastKeepaliveReceived = millis();
        // Report the battery now, not up to 60s later: the PRIMARY gates starts on it
        g_batteryCheckNow = true;

        // A test running at any point in this connect left the health check off
        ble.setScannerAutoRestart(true);

        // Stopping scanning doesn't cancel a connect already in flight, so this
        // link can land during a standalone test. End the test: it can't share
        // the motor queue with the PRIMARY's macrocycles.
        if (therapy.isRunning())
        {
            Serial.println(F("[TEST] PRIMARY linked - ending standalone test"));
            therapy.stop();
            if (safetyShutdownSema)
            {
                BaseType_t xHigherPriorityTaskWoken = pdFALSE;
                xSemaphoreGiveFromISR(safetyShutdownSema, &xHigherPriorityTaskWoken);
                portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
            }
        }
    }

    // Update state machine on relevant connections
    if ((deviceRole == DeviceRole::PRIMARY && type == ConnectionType::SECONDARY) ||
        (deviceRole == DeviceRole::SECONDARY && type == ConnectionType::PRIMARY))
    {
        stateMachine.transition(StateTrigger::CONNECTED);
    }

    // PRIMARY: Boot window logic for auto-start
    if (deviceRole == DeviceRole::PRIMARY)
    {
        if (type == ConnectionType::SECONDARY)
        {
            // Only the boot window is once-per-boot. Sync and keepalive reset
            // on every SECONDARY connect: behind the auto-start guard, a
            // rebooted SECONDARY kept the stale "valid" offset after the first
            // auto-start and early macrocycles were mistimed.
            if (!autoStartTriggered)
            {
                // SECONDARY connected - start 30-second boot window for phone
                bootWindowStart = millis();
                bootWindowActive = true;
                Serial.printf("[BOOT] SECONDARY connected at %lu - starting 30s boot window for phone\n",
                              (unsigned long)bootWindowStart);
            }

            // Initialize keepalive tracking (timeout detection starts when first PONG received)
            lastSecondaryKeepalive = millis();
            g_secondaryConnectedAt = millis();

            // Unknown until this SECONDARY reports (it does on connect).
            // The fault and motor check are cleared on disconnect instead: after
            // a late IDENTIFY this callback runs from update(), once the
            // SECONDARY's GLOVE_ERROR and MOTOR_STATUS have already arrived
            g_secondaryBatteryLevel = BatteryLevel::NORMAL;

            // Reset clock sync state
            syncProtocol.resetClockSync();

            // Try warm-start if recent disconnect (cache preserved across resetClockSync)
            if (syncProtocol.tryWarmStart())
            {
                Serial.println(F("[SYNC] Warm-start mode - need 3 confirmatory samples"));
            }
            else
            {
                Serial.println(F("[SYNC] Cold start - need 5 samples for sync"));
            }
        }
        else if (type == ConnectionType::PHONE && bootWindowActive)
        {
            // Phone connected within boot window - cancel auto-start
            bootWindowActive = false;
            Serial.println(F("[BOOT] Phone connected - boot window cancelled"));
        }

        if (type == ConnectionType::PHONE)
        {
            // Leave PHONE_DISCONNECTED when the phone comes back. Without this
            // the FSM entered PHONE_DISCONNECTED on PHONE_LOST but nothing ever
            // fired PHONE_RECONNECTED, so the state stuck forever even with the
            // phone connected. No-op in any other state.
            stateMachine.transition(StateTrigger::PHONE_RECONNECTED);
        }
    }

    // Quick haptic feedback on index finger (deferred - not safe in BLE callback)
    if (haptic.isEnabled(FINGER_INDEX))
    {
        deferredQueue.enqueue(DeferredWorkType::HAPTIC_PULSE, FINGER_INDEX, 30, 50);
    }
}

void onBLEDisconnect(uint16_t connHandle, ConnectionType type, uint8_t reason)
{
    const char *typeStr = "UNKNOWN";
    switch (type)
    {
    case ConnectionType::PHONE:
        typeStr = "PHONE";
        break;
    case ConnectionType::SECONDARY:
        typeStr = "SECONDARY";
        break;
    case ConnectionType::PRIMARY:
        typeStr = "PRIMARY";
        break;
    default:
        break;
    }

    Serial.printf("[DISCONNECT] Handle: %d, Type: %s, Reason: 0x%02X\n",
                  connHandle, typeStr, reason);

    // Log HCI disconnect reason for diagnostics (helps identify interference vs intentional)
    const char *reasonStr = "UNKNOWN";
    switch (reason)
    {
    case 0x08:
        reasonStr = "SUPERVISION_TIMEOUT";
        break;
    case 0x13:
        reasonStr = "REMOTE_TERMINATED";
        break;
    case 0x16:
        reasonStr = "LOCAL_TERMINATED";
        break;
    case 0x22:
        reasonStr = "LMP_TIMEOUT";
        break;
    case 0x3B:
        reasonStr = "CONN_PARAMS_REJECTED";
        break;
    }
    Serial.printf("[DISCONNECT] HCI Reason: %s\n", reasonStr);

    // Update state machine on relevant disconnections
    if ((deviceRole == DeviceRole::PRIMARY && type == ConnectionType::SECONDARY) ||
        (deviceRole == DeviceRole::SECONDARY && type == ConnectionType::PRIMARY))
    {
        // Record the reason here, whatever the FSM state: otherwise the loop's
        // safety shutdown can be first and record STOPPED
        if (therapy.isRunning())
        {
            therapy.stop(SessionEndReason::CONNECTION_LOST);
        }
        stateMachine.transition(StateTrigger::DISCONNECTED);

        // SAFETY: Signal main loop to execute motor shutdown
        // Cannot call safeMotorShutdown() directly here (BLE callback = ISR context, no I2C)
        // SP-C5 fix: Use semaphore instead of volatile bool to prevent missed signals
        if (safetyShutdownSema)
        {
            BaseType_t xHigherPriorityTaskWoken = pdFALSE;
            xSemaphoreGiveFromISR(safetyShutdownSema, &xHigherPriorityTaskWoken);
            portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
        }

        // PRIMARY: Cancel boot window when SECONDARY disconnects (prevents race condition
        // where stale bootWindowStart causes immediate auto-start on reconnection)
        if (deviceRole == DeviceRole::PRIMARY && bootWindowActive)
        {
            bootWindowActive = false;
            Serial.println(F("[BOOT] SECONDARY disconnected - boot window cancelled"));
        }

        // PRIMARY: Reset auto-start retry counter on SECONDARY disconnect
        // Prevents stale counter from causing immediate give-up on reconnection
        if (deviceRole == DeviceRole::PRIMARY)
        {
            g_autoStartRetryCount = 0;
            // The next SECONDARY starts with no fault, and INFO stops
            // reporting MOTS, until it reports
            g_secondaryFault = false;
            {
                PLATFORM_CRITICAL_ENTER();
                g_secondaryMotorChecks[0] = '\0';
                PLATFORM_CRITICAL_EXIT();
            }
        }
    }
    else if (deviceRole == DeviceRole::PRIMARY && type == ConnectionType::PHONE)
    {
        stateMachine.transition(StateTrigger::PHONE_LOST);
    }

    // Double haptic pulse on index finger (deferred - not safe in BLE callback)
    if (haptic.isEnabled(FINGER_INDEX))
    {
        deferredQueue.enqueue(DeferredWorkType::HAPTIC_DOUBLE_PULSE, FINGER_INDEX, 50, 50);
    }
}

// =============================================================================
// DEFERRED WORK EXECUTOR
// =============================================================================

/**
 * @brief Execute deferred work from DeferredQueue
 *
 * Called from main loop when work is dequeued. Handles haptic operations
 * that aren't safe in BLE callback context (I2C operations).
 */
void executeDeferredWork(DeferredWorkType type, uint8_t p1, uint8_t p2, uint32_t p3)
{
    // SAFETY: Skip feedback pulses in critical error states and during a session.
    // A pulse mid-session buzzes one finger alone, and its turn-off can cut a
    // therapy burst short. isRunning() covers PHONE_DISCONNECTED; isActiveState()
    // covers PAUSED and a SECONDARY following the PRIMARY's session.
    // Note: CONNECTION_LOST is intentionally NOT blocked - disconnect feedback pulses
    // (queued AFTER safety shutdown semaphore is signaled) should still execute for user feedback
    // Note: HAPTIC_HEAL is intentionally exempt - it never drives amplitude
    // (reconfigure + RTP=0 only) and healing is wanted even in fault states
    if (type == DeferredWorkType::HAPTIC_PULSE ||
        type == DeferredWorkType::HAPTIC_DOUBLE_PULSE)
    {
        TherapyState currentState = stateMachine.getCurrentState();
        if (currentState == TherapyState::ERROR ||
            currentState == TherapyState::CRITICAL_BATTERY)
        {
            Serial.println(F("[DEFERRED] Skipping haptic - safety state active"));
            return;
        }
        if (therapy.isRunning() || isActiveState(currentState))
        {
            Serial.println(F("[DEFERRED] Skipping haptic - session active"));
            return;
        }
    }

    switch (type)
    {
    case DeferredWorkType::HAPTIC_PULSE:
    {
        // p1=finger, p2=amplitude, p3=duration_ms
        uint8_t finger = p1;
        uint8_t amplitude = p2;
        uint16_t duration = static_cast<uint16_t>(p3);

        if (haptic.isEnabled(finger))
        {
            // Use ActivationQueue for proper timing - motor task handles deactivation
            uint64_t now = getMicros();
            activationQueue.enqueue(now, finger, amplitude, duration, 250);  // 250Hz default
        }
        break;
    }

    case DeferredWorkType::HAPTIC_DOUBLE_PULSE:
    {
        // p1=finger, p2=amplitude, p3=duration_ms (100ms gap between pulses)
        uint8_t finger = p1;
        uint8_t amplitude = p2;
        uint16_t duration = static_cast<uint16_t>(p3);

        if (haptic.isEnabled(finger))
        {
            // Use ActivationQueue for both pulses - motor task handles timing
            uint64_t now = getMicros();
            // First pulse
            activationQueue.enqueue(now, finger, amplitude, duration, 250);
            // Second pulse after duration + 100ms gap
            uint64_t secondPulseTime = now + ((uint64_t)(duration + 100) * 1000ULL);
            activationQueue.enqueue(secondPulseTime, finger, amplitude, duration, 250);
        }
        break;
    }

    case DeferredWorkType::HAPTIC_HEAL:
    {
        // Round-robin DRV2605 reset check (~200us); full reconfigure only
        // when a brownout is actually detected. Runs here (loop task) so
        // the BLE host task never blocks on I2C.
        haptic.verifyAndHeal();
        break;
    }

    case DeferredWorkType::HAPTIC_DEACTIVATE:
    {
        uint8_t finger = p1;
        haptic.deactivate(finger);
        break;
    }

    case DeferredWorkType::SCANNER_RESTART:
    {
        // Restart BLE scanner
        if (deviceRole == DeviceRole::SECONDARY)
        {
            ble.startScanning();
        }
        break;
    }

    default:
        break;
    }
}

// =============================================================================
// MENU COMMAND DEFERRAL
// =============================================================================
// Bluefruit dispatches BLE data callbacks on its "Callback" task, whose stack is
// a hard-coded 3KB (CALLBACK_STACK_SZ = 256*3 in the core's main.cpp - a plain
// #define, so it cannot be raised from platformio.ini).
//
// Running menu.handleCommand() there overflows it. Measured on v2 with both the
// phone and the SECONDARY connected: headroom reaches 0 bytes inside
// SESSION_START, at _therapy->startSession(). The chain is
//   onBLEMessage -> handleCommand -> handleSessionStart -> startSession
//   -> generateNextPattern -> macrocycle callback (Macrocycle copy + >=200B
//      serialize buffer) -> sendToSecondary
// plus several Serial.printf frames (vsnprintf costs ~0.5KB each on ARM newlib).
// The overflow corrupted adjacent memory, which is why the same defect appeared
// as a freeze, as a garbled "Command: <junk>ION_START", and as a USB drop.
//
// So phone/menu commands are copied here and executed from loop() instead, which
// is the pattern DeferredQueue already documents for BLE-callback work. The same
// applies to the NimBLE host task on ESP32. So are the TEST/STOP shortcuts and a
// SECONDARY's flash-saving setting syncs (see onBLEMessage). Timing-critical
// PRIMARY<->SECONDARY traffic (PING/PONG, MC:, session control) is deliberately
// NOT deferred: it is hard-real-time and stays on its existing inline path.
//
// One command executes per loop() pass, matching deferredQueue.processOne().
static constexpr uint8_t MENU_CMD_QUEUE_DEPTH = 4;
static constexpr size_t MENU_CMD_MAX_LEN = 256;

struct PendingMenuCommand
{
    char text[MENU_CMD_MAX_LEN];
    bool allowInternal;
    volatile bool ready;  // published last, after text is filled
};

// Bench test shortcuts, handled outside MenuController
static bool isTestStart(const char *m) { return strcmp(m, "TEST") == 0 || strcmp(m, "test") == 0; }
static bool isTestStop(const char *m) { return strcmp(m, "STOP") == 0 || strcmp(m, "stop") == 0; }

// Settings the PRIMARY syncs to a SECONDARY (SECONDARY only)
static bool isSettingSync(const char *m)
{
    return strncmp(m, "LED_OFF_SYNC:", 13) == 0 || strncmp(m, "DEBUG_SYNC:", 11) == 0;
}

static void applySettingSync(const char *m)
{
    if (strncmp(m, "LED_OFF_SYNC:", 13) == 0)
    {
        int value = atoi(m + 13);
        profiles.setTherapyLedOff(value != 0);
        profiles.saveSettings();
        Serial.printf("[SYNC] LED_OFF_SYNC received: %d\n", value);

        // Update LED immediately if currently running therapy
        if (stateMachine.getCurrentState() == TherapyState::RUNNING)
        {
            applyLed();
        }
        return;
    }

    int value = atoi(m + 11);
    profiles.setDebugMode(value != 0);
    profiles.saveSettings();
    Serial.printf("[SYNC] DEBUG_SYNC received: %d\n", value);
}

static PendingMenuCommand s_menuCmdQueue[MENU_CMD_QUEUE_DEPTH];
static volatile uint8_t s_menuCmdHead = 0;
static volatile uint8_t s_menuCmdTail = 0;
static volatile uint8_t s_menuCmdCount = 0;

/**
 * @brief Copy a menu command for later execution in loop() context.
 *
 * Called from the BLE callback (Bluefruit callback task / NimBLE host task) and
 * from loop() via serial commands, so it must stay multi-producer safe.
 * Reserve-fill-publish: the slot is claimed under a critical section, filled
 * outside it, and only then marked ready - so loop() can never read a
 * half-written command.
 *
 * @return false if the command is too long or the queue is full (caller warns).
 */
bool enqueueMenuCommand(const char *message, bool allowInternal)
{
    const size_t len = strlen(message);
    if (len >= MENU_CMD_MAX_LEN)
    {
        return false;
    }

    PLATFORM_CRITICAL_ENTER();
    if (s_menuCmdCount >= MENU_CMD_QUEUE_DEPTH)
    {
        PLATFORM_CRITICAL_EXIT();
        return false;
    }
    const uint8_t slot = s_menuCmdTail;
    s_menuCmdTail = static_cast<uint8_t>((s_menuCmdTail + 1) % MENU_CMD_QUEUE_DEPTH);
    s_menuCmdCount++;
    PLATFORM_CRITICAL_EXIT();

    memcpy(s_menuCmdQueue[slot].text, message, len + 1);
    s_menuCmdQueue[slot].allowInternal = allowInternal;

    platformMemoryBarrier();
    s_menuCmdQueue[slot].ready = true;
    return true;
}

/** Execute at most one queued menu command. Call from loop() only. */
void processPendingMenuCommand()
{
    // Each PLATFORM_CRITICAL_ENTER declares its own `_pm`, so every critical
    // section needs its own scope (see the note in platform.h).
    bool empty;
    uint8_t slot;
    {
        PLATFORM_CRITICAL_ENTER();
        empty = (s_menuCmdCount == 0);
        slot = s_menuCmdHead;
        PLATFORM_CRITICAL_EXIT();
    }

    if (empty || !s_menuCmdQueue[slot].ready)
    {
        return;  // empty, or the producer is still filling this slot
    }
    platformMemoryBarrier();

    const char *text = s_menuCmdQueue[slot].text;
    if (isTestStart(text))
    {
        startTherapyTest();
    }
    else if (isTestStop(text))
    {
        stopTherapyTest();
    }
    else if (deviceRole == DeviceRole::SECONDARY && isSettingSync(text))
    {
        applySettingSync(text);
    }
    else
    {
        menu.handleCommand(text, s_menuCmdQueue[slot].allowInternal);
    }

    s_menuCmdQueue[slot].ready = false;
    {
        PLATFORM_CRITICAL_ENTER();
        s_menuCmdHead = static_cast<uint8_t>((s_menuCmdHead + 1) % MENU_CMD_QUEUE_DEPTH);
        s_menuCmdCount--;
        PLATFORM_CRITICAL_EXIT();
    }
}

void onBLEMessage(uint16_t connHandle, const char *message, uint64_t rxTimestamp)
{
    // rxTimestamp is captured at the earliest possible point in the BLE stack
    // (immediately when data is received in _onUartRx/_onClientUartRx)
    // This provides maximum accuracy for PTP clock synchronization

    // Deferred to loop(), not executed here (see MENU COMMAND DEFERRAL above):
    // - TEST/STOP on either role: standalone hardware tests. startTherapyTest()
    //   runs the session-start chain that overflows the callback stack, and
    //   stopTherapyTest() does I2C.
    // - LED_OFF_SYNC/DEBUG_SYNC on a SECONDARY: they save settings to flash.
    // - Menu commands on a PRIMARY. Commands from an identified PHONE connection
    //   always dispatch, even if they happen to match an internal
    //   (PRIMARY<->SECONDARY sync) prefix.
    bool fromPhone = ble.getConnectionType(connHandle) == ConnectionType::PHONE;
    if (isTestStart(message) || isTestStop(message) ||
        (deviceRole == DeviceRole::SECONDARY && isSettingSync(message)) ||
        (deviceRole == DeviceRole::PRIMARY && (fromPhone || !menu.isInternalMessage(message))))
    {
        // Returning unconditionally is safe: TEST/STOP and the setting syncs
        // always returned. On a PRIMARY, every handler below matches only
        // internal messages (BATRESPONSE:, sync protocol), and an internal
        // message reaches the PRIMARY clause only from the phone.
        if (!enqueueMenuCommand(message, fromPhone))
        {
            Serial.println(F("[BLE] WARN: menu command queue full or oversized - dropped"));
        }
        return;
    }

    // Handle CALIB_BUZZ from PRIMARY (SECONDARY only)
    if (deviceRole == DeviceRole::SECONDARY && strncmp(message, "CALIB_BUZZ:", 11) == 0)
    {
        int finger, intensity, duration;
        if (sscanf(message + 11, "%d:%d:%d", &finger, &intensity, &duration) == 3 &&
            finger >= 0 && finger < MAX_ACTUATORS &&
            intensity >= 0 && intensity <= 100 &&
            duration >= 50 && duration <= 2000)
        {
            menu.calibrationBuzz(static_cast<uint8_t>(finger),
                                 static_cast<uint8_t>(intensity),
                                 static_cast<uint16_t>(duration));
        }
        return;
    }

    // Handle CALIB_STOP from PRIMARY (SECONDARY only): cancel any relayed
    // one-shot buzz; hardware deactivation happens in loop()
    if (deviceRole == DeviceRole::SECONDARY && strcmp(message, "CALIB_STOP") == 0)
    {
        menu.cancelCalibrationBuzz();
        return;
    }

    // Handle GET_BATTERY from PRIMARY (SECONDARY only)
    // Replies with the last motor-idle reading: a fresh read here would block the
    // BLE callback (ADC delays / I2C) and could catch a pulse's sag
    if (strcmp(message, "GET_BATTERY") == 0)
    {
        if (deviceRole == DeviceRole::SECONDARY)
        {
            char response[32];
            snprintf(response, sizeof(response), "BATRESPONSE:%.2f", (float)g_trustedBatteryVoltage);
            ble.sendToPrimary(response);
        }
        return;
    }

    // Handle BATRESPONSE from SECONDARY (PRIMARY only)
    // ISR-safe: only sets volatile fields; actual response is built in loop()
    if (deviceRole == DeviceRole::PRIMARY && strncmp(message, "BATRESPONSE:", 12) == 0)
    {
        char *end = nullptr;
        float voltage = strtof(message + 12, &end);
        menu.setSecondaryBatteryVoltage(voltage);
        // Periodic pushes carry the SECONDARY's own level; GET_BATTERY replies don't
        if (end && *end == '|')
        {
            int level = atoi(end + 1);
            if (level >= (int)BatteryLevel::NORMAL && level <= (int)BatteryLevel::CRITICAL)
            {
                g_secondaryBatteryLevel = (BatteryLevel)level;
            }
        }
        return;
    }

    // SECONDARY has a boot hardware fault (PRIMARY only)
    if (deviceRole == DeviceRole::PRIMARY && strcmp(message, "GLOVE_ERROR") == 0 &&
        ble.getConnectionType(connHandle) == ConnectionType::SECONDARY)
    {
        g_secondaryFault = true;
        Serial.println(F("[ERROR] SECONDARY reports a hardware fault - sessions refused"));
        return;
    }

    // SECONDARY's boot motor check, for INFO MOTS (PRIMARY only). A warning,
    // not a fault. No Serial here (BLE task): store it for loop() under the
    // lock; a malformed list is dropped.
    if (deviceRole == DeviceRole::PRIMARY && strncmp(message, "MOTOR_STATUS:", 13) == 0)
    {
        MotorCheck checks[MAX_ACTUATORS];
        char tokens[MOTOR_CHECKS_BUFFER_SIZE];
        if (ble.getConnectionType(connHandle) == ConnectionType::SECONDARY &&
            parseMotorChecks(message + 13, checks, MAX_ACTUATORS) &&
            formatMotorChecks(checks, MAX_ACTUATORS, tokens, sizeof(tokens)))
        {
            PLATFORM_CRITICAL_ENTER();
            memcpy(g_secondaryMotorChecks, tokens, sizeof(tokens));
            PLATFORM_CRITICAL_EXIT();
        }
        return;
    }

    // Handle MACROCYCLE messages (special format - not standard SyncCommand)
    // Format: MC:seq|baseTime|count|d,f,a,dur,fo|...
    if (strncmp(message, "MC:", 3) == 0)
    {
        if (deviceRole == DeviceRole::SECONDARY)
        {
            // Track connectivity - MACROCYCLE proves PRIMARY is alive. Cheap volatile
            // writes only; the loop-context reconciliation block does any FSM recovery
            // (keeping transitions + LED/Serial off the BLE host task / PTP path).
            lastKeepaliveReceived = millis();
            g_lastMacrocycleReceivedMs = millis();

            // Every macrocycle gets one ACK saying what this glove did with it
            auto sendAckFor = [](uint32_t seq, MacrocycleAckStatus status, int32_t marginMs) {
                SyncCommand ackCmd = SyncCommand::createMacrocycleAck(seq, status, marginMs);
                char ackBuffer[64];  // worst case ~52 chars; serializeData() truncates silently
                if (ackCmd.serialize(ackBuffer, sizeof(ackBuffer)))
                {
                    ble.sendToPrimary(ackBuffer);
                }
            };

            // Parse macrocycle from V2 format (includes clock offset)
            Macrocycle mc;
            if (SyncCommand::deserializeMacrocycle(message, strlen(message), mc))
            {
                auto sendAck = [&](MacrocycleAckStatus status, int32_t marginMs) {
                    sendAckFor(mc.sequenceId, status, marginMs);
                };

                // Apply clock offset from PRIMARY (V2 format)
                // PRIMARY calculated this offset and sent it in the message
                // CRITICAL: Cast baseTime to signed before adding signed offset,
                // otherwise negative offset becomes large positive when implicitly converted
                // Recover any DRV2605 that reset since configuration (VBat
                // brownout leaves it in standby, silently ignoring this
                // macrocycle's activations). Deferred to the main loop: this
                // handler runs in the BLE host task, which must never block
                // on I2C - a delayed PING/PONG here would inflate an RTT
                // sample. The loop picks it up within a few ms, still well
                // inside the >=35ms scheduling lead window.
                deferredQueue.enqueue(DeferredWorkType::HAPTIC_HEAL);

                // NOTE: No absolute bound on the offset itself - it is the
                // boot-time difference between the two devices, which is
                // arbitrarily large on reconnect (e.g. one glove rebooted).
                // Validity is checked below via localBaseTime instead.
                int64_t offset = mc.clockOffset;

                uint64_t localBaseTime = static_cast<uint64_t>(static_cast<int64_t>(mc.baseTime) + offset);

                // SAFETY: Validate localBaseTime is reasonable (within ±30 seconds of now)
                uint64_t nowUs = getMicros();

                // Debug logging for offset application
                if (profiles.getDebugMode())
                {
                    int64_t timeUntilExec = static_cast<int64_t>(localBaseTime) - static_cast<int64_t>(nowUs);
                    Serial.printf("[MACROCYCLE] Received seq=%lu offset=%ld baseTime=%lu -> localBaseTime=%lu (rxAt=%lu, timeUntilExec=%ld)\n",
                                  (unsigned long)mc.sequenceId,
                                  (long)offset,
                                  (unsigned long)(mc.baseTime / 1000),
                                  (unsigned long)(localBaseTime / 1000),
                                  (unsigned long)(nowUs / 1000),
                                  (long)(timeUntilExec / 1000));
                }
                int64_t timeDiff = static_cast<int64_t>(localBaseTime) - static_cast<int64_t>(nowUs);
                // Corruption guard: legitimate values are about 300ms ahead
                // (every macrocycle goes out at its prepare point), minus BLE
                // delivery time. 5s is well clear of that while still
                // rejecting a corrupt offset/baseTime that would otherwise
                // schedule far-off activations. Late events are dropped one
                // by one below.
                constexpr int64_t MAX_TIME_DIFF = 5000000LL;  // 5 seconds
                if (timeDiff > MAX_TIME_DIFF || timeDiff < -MAX_TIME_DIFF)
                {
                    // SP-C3 fix: Use split print for 64-bit value (ARM long is 32-bit)
                    int64_t diffSec = timeDiff / 1000000;
                    Serial.printf("[ERROR] MACROCYCLE rejected: baseTime %ld seconds from now\n",
                                  (long)diffSec);  // Division reduces to 32-bit safe range
                    // The PRIMARY skips it too, so one hand never plays alone
                    sendAck(MacrocycleAckStatus::REJECTED, 0);
                    return;
                }

                // Critical battery or a hardware fault: motors stay off until the
                // PRIMARY ends the session
                TherapyState mcState = stateMachine.getCurrentState();
                if (mcState == TherapyState::CRITICAL_BATTERY || mcState == TherapyState::ERROR)
                {
                    sendAck(MacrocycleAckStatus::REFUSED, 0);
                    return;
                }

                // TP-1: Stage all events via lock-free buffer (ISR-safe)
                // Main loop will forward to activationQueue and call scheduleNext()
                //
                // Skip invalid events (garbage from truncated messages) and
                // events already past their time: the PRIMARY played them on
                // time, so playing them now would put this hand out of step
                auto isValid = [](const MacrocycleEvent& evt) {
                    return evt.amplitude > 0 && evt.finger < MAX_ACTUATORS;
                };
                // Fresh clock: debug logging above may have taken a few ms.
                // Signed difference, so a localBaseTime just below zero (glove
                // booted under 5 s ago) still counts as late
                const uint64_t stageNowUs = getMicros();
                auto isLate = [&](const MacrocycleEvent& evt) {
                    uint64_t localActivateTime = localBaseTime + (evt.deltaTimeMs * 1000ULL);
                    return static_cast<int64_t>(localActivateTime - stageNowUs) <
                           -static_cast<int64_t>(MACROCYCLE_LATE_EVENT_TOLERANCE_US);
                };
                auto isPlayable = [&](const MacrocycleEvent& evt) {
                    return isValid(evt) && !isLate(evt);
                };

                uint8_t validEvents = 0;
                uint8_t lastValidIndex = 0;
                uint8_t lateEvents = 0;
                // Margin for the ACK: now to the macrocycle's first event,
                // late ones included, so a frame that missed its first event
                // reports a negative margin
                int64_t marginUs = INT64_MAX;

                // First pass: count valid events to mark the last one
                for (uint8_t i = 0; i < mc.eventCount; i++)
                {
                    const MacrocycleEvent& evt = mc.events[i];
                    if (!isValid(evt))
                    {
                        continue;
                    }
                    marginUs = std::min(marginUs, static_cast<int64_t>(
                        localBaseTime + (evt.deltaTimeMs * 1000ULL) - stageNowUs));
                    if (isLate(evt))
                    {
                        lateEvents++;
                        continue;
                    }
                    lastValidIndex = i;
                    validEvents++;
                }

                if (lateEvents > 0)
                {
                    Serial.printf("[MACROCYCLE] Dropped %u late events (seq=%lu)\n",
                                  lateEvents, (unsigned long)mc.sequenceId);
                }

                // Only a macrocycle with something to play replaces the queue
                if (validEvents > 0)
                {
                    motorEventBuffer.beginMacrocycle();
                }

                // Second pass: stage all valid events
                for (uint8_t i = 0; i < mc.eventCount; i++)
                {
                    const MacrocycleEvent& evt = mc.events[i];
                    if (!isPlayable(evt))
                    {
                        continue;
                    }

                    uint64_t localActivateTime = localBaseTime + (evt.deltaTimeMs * 1000ULL);
                    uint16_t freqHz = evt.getFrequencyHz();
                    bool isLast = (i == lastValidIndex);

                    motorEventBuffer.stage(localActivateTime, evt.finger, evt.amplitude,
                                           evt.durationMs, freqHz, isLast);
                }

                // Note: scheduleNext() will be called by main loop after forwarding events
                // Serial.printf moved to main loop to avoid ISR context I/O

                // Send ACK immediately. Nothing playable (every event late or
                // invalid): reject it so the PRIMARY doesn't play it alone
                if (validEvents > 0)
                {
                    sendAck(MacrocycleAckStatus::SCHEDULED, static_cast<int32_t>(marginUs / 1000));
                }
                else
                {
                    sendAck(MacrocycleAckStatus::REJECTED, 0);
                }
            }
            else
            {
                Serial.println(F("[ERROR] Failed to parse MACROCYCLE"));
                // Reject it if the sequence ID is still readable, so the
                // PRIMARY skips it too
                char* seqEnd;
                const uint32_t seq = strtoul(message + 3, &seqEnd, 10);
                if (seqEnd != message + 3 && *seqEnd == '|')
                {
                    sendAckFor(seq, MacrocycleAckStatus::REJECTED, 0);
                }
            }
        }
        return;
    }

    // Handle MACROCYCLE_ACK messages
    if (strncmp(message, "MC_ACK:", 7) == 0)
    {
        // Only the SECONDARY's ACKs count: an unidentified central must not be
        // able to clear the queue or feed the keepalive
        if (deviceRole == DeviceRole::PRIMARY &&
            ble.getConnectionType(connHandle) == ConnectionType::SECONDARY)
        {
            lastSecondaryKeepalive = millis();
            // No Serial here (BLE task): stash the result for loop()
            SyncCommand cmd;
            if (!cmd.deserialize(message) || !cmd.hasData("1"))
            {
                return;
            }
            MacrocycleAckStash stash = {};
            stash.seq = cmd.getSequenceId();
            stash.status = static_cast<MacrocycleAckStatus>(cmd.getDataInt("0"));
            stash.marginMs = cmd.getDataInt("1");
            stash.pending = true;
            {
                PLATFORM_CRITICAL_ENTER();
                g_ackStash = stash;
                PLATFORM_CRITICAL_EXIT();
            }
        }
        return;
    }

    // Parse sync/internal commands
    SyncCommand cmd;
    if (cmd.deserialize(message))
    {
        // Handle specific command types
        switch (cmd.getType())
        {
        case SyncCommandType::PING:
            // SECONDARY: Reply with PONG. T2 = rxTimestamp (earliest BLE-stack
            // capture); T3 is stamped by the BLE manager at SoftDevice handoff
            // so SECONDARY main-loop latency no longer inflates measured RTT.
            if (deviceRole == DeviceRole::SECONDARY)
            {
                // Track connectivity - PING proves PRIMARY is alive. Recovery from a
                // spurious CONNECTION_LOST is handled in the loop-context reconciliation
                // block, not here, so this stays off the PTP timing path (this runs just
                // before sendPongStamped below).
                lastKeepaliveReceived = millis();

                uint64_t rxAnchor = 0;
#if SYNC_ANCHOR_TIMESTAMPING_ENABLED
                // Anchor of the connection event that delivered this PING.
                // SECONDARY is a single-link central: anchors are unambiguous.
                if (!radioAnchorFindBefore(rxTimestamp, SYNC_ANCHOR_RX_WINDOW_US, rxAnchor))
                {
                    rxAnchor = 0;  // No anchor - PRIMARY falls back to PTP
                }
#endif
                ble.sendPongStamped(connHandle, cmd.getSequenceId(), rxTimestamp, rxAnchor);
            }
            break;

        case SyncCommandType::PONG:
        {
            // PRIMARY: Any PONG proves SECONDARY is alive (keepalive)
            // Update keepalive UNCONDITIONALLY - don't require pingT1 > 0
            // (PONG might arrive late after pingT1 cleared, but still proves link alive)
            if (deviceRole == DeviceRole::PRIMARY)
            {
                lastSecondaryKeepalive = millis();
            }

            // PRIMARY: Calculate RTT and PTP clock offset (requires valid pingT1)
            // Read T1 and its sequence id as one unit: onTxStamped publishes
            // them together, and on v3 it runs on the other core
            uint64_t t1_atomic;
            uint32_t expectedSeq;
            {
                PLATFORM_CRITICAL_ENTER();
                t1_atomic = pingT1;
                expectedSeq = pingSeq;
                PLATFORM_CRITICAL_EXIT();
            }
            if (deviceRole == DeviceRole::PRIMARY && t1_atomic > 0)
            {
                // Reject cross-exchange pairing: a late PONG from a previous
                // PING must not be paired with the current in-flight T1
                if (cmd.getSequenceId() != expectedSeq)
                {
                    if (profiles.getDebugMode())
                    {
                        Serial.printf("[SYNC] Stale PONG seq=%lu (expected %lu) - ignored\n",
                                      (unsigned long)cmd.getSequenceId(),
                                      (unsigned long)expectedSeq);
                    }
                    break;
                }

                // T4 = rxTimestamp captured at callback entry (before parsing)
                // This gives us the most accurate receive timestamp
                uint64_t t4 = rxTimestamp;
                uint64_t t1 = t1_atomic;

                // Parse T2 and T3 from PONG data
                // Format depends on whether high bits are used (see createPongWithTimestamps)
                // C4 fix: Use getDataUnsigned to avoid sign extension when values > 2^31
                uint64_t t2, t3;
                uint64_t secondaryAnchor = 0;
                if (cmd.hasData("2"))
                {
                    // Full 64-bit: T2High|T2Low|T3High|T3Low[|AnchHigh|AnchLow]
                    uint32_t t2High = cmd.getDataUnsigned("0", 0);
                    uint32_t t2Low = cmd.getDataUnsigned("1", 0);
                    uint32_t t3High = cmd.getDataUnsigned("2", 0);
                    uint32_t t3Low = cmd.getDataUnsigned("3", 0);
                    t2 = ((uint64_t)t2High << 32) | t2Low;
                    t3 = ((uint64_t)t3High << 32) | t3Low;
                    if (cmd.hasData("4"))
                    {
                        secondaryAnchor = ((uint64_t)cmd.getDataUnsigned("4", 0) << 32) |
                                          cmd.getDataUnsigned("5", 0);
                    }
                }
                else
                {
                    // Simple 32-bit: T2|T3
                    t2 = static_cast<uint64_t>(cmd.getDataUnsigned("0", 0));
                    t3 = static_cast<uint64_t>(cmd.getDataUnsigned("1", 0));
                }
                (void)secondaryAnchor;  // no-op when anchor timestamping is compiled out

                // Calculate RTT using IEEE 1588 PTP formula (excludes SECONDARY processing)
                // RTT = (T4 - T1) - (T3 - T2)
                // This isolates network latency from SECONDARY processing time
                uint32_t processingTime = (uint32_t)(t3 - t2);
                uint32_t totalRoundTrip = (uint32_t)(t4 - t1);

                // Bounds check: processing time should be positive and reasonable
                if (t3 < t2) {
                    Serial.println("[SYNC] WARNING: Negative processing time detected (clock error)");
                    processingTime = 0;  // Fallback to prevent underflow
                } else if (processingTime > 10000) {  // >10ms is excessive
                    Serial.printf("[SYNC] WARNING: Excessive processing time: %lu us\n",
                                  (unsigned long)processingTime);
                }

                uint32_t rtt = totalRoundTrip - processingTime;

#ifdef DEBUG_SYNC_TIMING
                Serial.printf("[RTT] Total: %lu us, Processing: %lu us, Network: %lu us\n",
                              (unsigned long)totalRoundTrip,
                              (unsigned long)processingTime,
                              (unsigned long)rtt);
#endif

                // Calculate PTP clock offset
                int64_t offset = syncProtocol.calculatePTPOffset(t1, t2, t3, t4);
                bool skipSample = false;
#if SYNC_ANCHOR_TIMESTAMPING_ENABLED
                // Anchor-paired offset: PRIMARY's anchor of the connection
                // event that carried the PING (first anchor after the
                // late-stamped T1 handoff) vs SECONDARY's anchor of the same
                // event. A PING handed off inside the notification lead pairs
                // with the next event instead, so the pairing is shifted by
                // whole connection intervals to match the coarse reference.
                // Without a usable anchor the coarse reference itself is used:
                // the raw PTP offset is off by half the difference between the
                // two legs' delays (measured at up to 5ms).
                const uint32_t connIntervalUs =
                    static_cast<uint32_t>(ble.getConnectionIntervalMs(connHandle) * 1000.0f + 0.5f);
                const int64_t ptpOffset = offset;
                syncProtocol.addCoarseOffsetSample(ptpOffset, rtt, connIntervalUs);

                bool anchorUsed = false;
                uint64_t primaryAnchor = 0;
                if (secondaryAnchor != 0 &&
                    radioAnchorFindAfter(t1, SYNC_ANCHOR_TX_WINDOW_US, primaryAnchor))
                {
                    int64_t anchorOffset = (int64_t)secondaryAnchor - (int64_t)primaryAnchor
                                           - (int64_t)SYNC_ANCHOR_BIAS_US;
                    int64_t snapped = 0;
                    int32_t intervals = 0;
                    if (syncProtocol.snapAnchorOffset(anchorOffset, connIntervalUs, snapped, intervals))
                    {
                        if (profiles.getDebugMode())
                        {
                            Serial.printf("[SYNC] anchorOffset=%ld ptpOffset=%ld delta=%ld shift=%ld\n",
                                          (long)snapped, (long)ptpOffset,
                                          (long)(snapped - ptpOffset), (long)intervals);
                        }
                        offset = snapped;
                        anchorUsed = true;
                    }
                    else if (profiles.getDebugMode())
                    {
                        // No reference yet, or a phone-link/advertising anchor
                        // (those aren't a whole number of intervals off)
                        Serial.printf("[SYNC] anchor rejected: anchorOffset=%ld\n", (long)anchorOffset);
                    }
                }
                // The first exchanges after a (re)connect come before the
                // reference exists. Their raw PTP offsets would set the initial
                // median milliseconds off, so they are skipped, up to a limit.
                static uint8_t acquireSkips = 0;
                if (syncProtocol.isClockSyncValid())
                {
                    acquireSkips = 0;
                }
                int64_t coarseOffset = 0;
                if (!anchorUsed && syncProtocol.getCoarseOffset(coarseOffset))
                {
                    offset = coarseOffset;
                    if (profiles.getDebugMode())
                    {
                        Serial.printf("[SYNC] no usable anchor: coarseOffset=%ld ptpOffset=%ld\n",
                                      (long)coarseOffset, (long)ptpOffset);
                    }
                }
                else if (!anchorUsed && !syncProtocol.isClockSyncValid() &&
                         acquireSkips < SYNC_ANCHOR_ACQUIRE_SKIP_LIMIT)
                {
                    acquireSkips++;
                    skipSample = true;
                    if (profiles.getDebugMode())
                    {
                        Serial.println(F("[SYNC] waiting for the anchor reference - sample skipped"));
                    }
                }
#endif

                // Quality-gated update: routes to initial sample collection
                // until valid, then applies RTT + lucky-packet + innovation
                // gates before the maintenance EMA (a single retransmission-
                // affected exchange must not corrupt the offset mid-therapy)
                bool sampleAccepted = !skipSample &&
                                      syncProtocol.updateOffsetEMAWithQuality(offset, rtt);

                // Also update RTT-based latency for backward compatibility
                syncProtocol.updateLatency(rtt);

                // Record RTT for latency metrics (if enabled)
                if (latencyMetrics.enabled) {
                    latencyMetrics.recordRtt(rtt);
                }

                // Sync sample logging (DEBUG only)
                if (profiles.getDebugMode())
                {
                    Serial.printf("[SYNC] RTT=%lu offset=%ld phone=%d samples=%u %s\n",
                                  (unsigned long)rtt,
                                  (long)offset,
                                  ble.isPhoneConnected() ? 1 : 0,
                                  syncProtocol.getOffsetSampleCount(),
                                  sampleAccepted ? "" : "(rejected)");
                }

                // Use atomic writes for consistency with atomic reads
                atomicWrite64(&pingT1, 0);
                atomicWrite64(&pingStartTime, 0);
            }
        }
        break;

        case SyncCommandType::BUZZ:
        {
            // BUZZ command deprecated - MACROCYCLE-only architecture
            Serial.println(F("[WARN] Received deprecated BUZZ command - firmware uses MACROCYCLE only"));
            // Note: BUZZ enum kept for protocol versioning, but command is no longer supported
        }
        break;

        case SyncCommandType::START_SESSION:
            Serial.println(F("[SESSION] Start requested"));
            stateMachine.transition(StateTrigger::START_SESSION);
            break;

        case SyncCommandType::PAUSE_SESSION:
            Serial.println(F("[SESSION] Pause requested"));
            stateMachine.transition(StateTrigger::PAUSE_SESSION);
            break;

        case SyncCommandType::RESUME_SESSION:
            Serial.println(F("[SESSION] Resume requested"));
            stateMachine.transition(StateTrigger::RESUME_SESSION);
            break;

        case SyncCommandType::STOP_SESSION:
            Serial.println(F("[SESSION] Stop requested"));
            // The session is over: recovery must not read a macrocycle from
            // before the stop as "therapy active" and restart RUNNING
            g_lastMacrocycleReceivedMs = 0;
            // emergencyStop() alone left already-scheduled macrocycle events
            // buzzing for up to ~2s, and took the I2C mutex on the BLE task.
            // The loop's safety shutdown clears the queues and stops motors.
            if (safetyShutdownSema)
            {
                xSemaphoreGive(safetyShutdownSema);
            }
            stateMachine.transition(StateTrigger::STOP_SESSION);
            // Complete the stop like every other stop path — without STOPPED the
            // SECONDARY sticks in STOPPING (yellow blink) after a phone-initiated stop.
            stateMachine.transition(StateTrigger::STOPPED);
            break;

        case SyncCommandType::DEBUG_FLASH:
            // SECONDARY: Flash LED (with PTP scheduling if available)
            if (deviceRole == DeviceRole::SECONDARY && profiles.getDebugMode())
            {
                // Check if this is a PTP sync command with scheduled flash time
                // The flash time is already on this glove's clock: the
                // PRIMARY converted it with its clock offset before sending
                // (a SECONDARY never holds a valid clock sync of its own)
                bool hasPTPTime = cmd.hasData("0");
                if (hasPTPTime)
                {
                    // Parse flash time from command
                    uint64_t flashTime;
                    if (cmd.hasData("1"))
                    {
                        // Full 64-bit: timeHigh|timeLow
                        // SP-C1 fix: Use getDataUnsigned() to avoid sign extension for values > 2^31
                        uint32_t timeHigh = cmd.getDataUnsigned("0", 0);
                        uint32_t timeLow = cmd.getDataUnsigned("1", 0);
                        flashTime = ((uint64_t)timeHigh << 32) | timeLow;
                    }
                    else
                    {
                        // Simple 32-bit
                        // SP-C1 fix: Use getDataUnsigned() to avoid sign extension
                        flashTime = static_cast<uint64_t>(cmd.getDataUnsigned("0", 0));
                    }

                    // NON-BLOCKING FIX: Schedule flash for later instead of busy-waiting
                    // The old code used delayMicroseconds() which blocked BLE callback
                    // processing for ~300ms, causing MACROCYCLE messages to queue up
                    // and arrive after their scheduled execution time.
                    // Now we store the flash time and check it in the main loop.
                    // Use atomic write since this runs in BLE callback (ISR) context
                    atomicWrite64(&g_pendingFlashTime, flashTime);
                    g_pendingFlashActive = true;
                }
                else
                {
                    // Legacy mode: flash immediately
                    triggerDebugFlash();
                }
            }
            break;

        // Note: MACROCYCLE and MACROCYCLE_ACK are handled above (special format)
        // These cases won't be reached since MC: messages are intercepted earlier

        default:
            break;
        }
    }
}

// =============================================================================
// THERAPY CALLBACKS
// =============================================================================

// Set when a macrocycle could not be queued for the SECONDARY: the PRIMARY
// then skips it too rather than buzzing one hand
bool g_skipLocalMacrocycle = false;

void onSendMacrocycle(const Macrocycle& macrocycle)
{
    // PRIMARY: Send entire macrocycle (up to MACROCYCLE_MAX_EVENTS events) to
    // SECONDARY in a single message
    // SECONDARY will apply clock offset once and schedule all activations

    g_skipLocalMacrocycle = false;
    // loop() only acts on a SECONDARY rejection of this sequence ID, so a
    // late rejection of an older macrocycle never clears this one's events
    g_lastSentMacrocycleSeq = macrocycle.sequenceId;
    g_lastSentMacrocycleBaseUs = macrocycle.baseTime;
    if (deviceRole != DeviceRole::PRIMARY || !ble.isSecondaryConnected())
    {
        return;
    }

    // No clock offset to send (sync not converged yet): the SECONDARY would
    // play at an arbitrary time, so neither glove plays this one
    if (!syncProtocol.hasUsableOffset())
    {
        g_skipLocalMacrocycle = true;
        if (g_consecutiveRejections < UINT8_MAX)
        {
            g_consecutiveRejections++;
        }
        Serial.printf("[MACROCYCLE] No clock sync - skipping seq=%lu on both gloves\n",
                      (unsigned long)macrocycle.sequenceId);
        return;
    }

    // A new macrocycle replaces queued activations; pending turn-offs still
    // run, so a motor that is on is never stranded (PRIMARY will enqueue via callbacks)
    activationQueue.clearActivations();

    // Make a local copy to set clock offset (callback receives const reference)
    Macrocycle mcCopy = macrocycle;

    // Set clock offset for SECONDARY (V2 format)
    // This allows SECONDARY to convert PRIMARY's baseTime to its local clock
    mcCopy.clockOffset = syncProtocol.getCorrectedOffset();

    // Serialize macrocycle to buffer
    char buffer[MESSAGE_BUFFER_SIZE];
    if (SyncCommand::serializeMacrocycle(buffer, sizeof(buffer), mcCopy))
    {
        if (!ble.sendToSecondary(buffer))
        {
            g_skipLocalMacrocycle = true;
            Serial.println(F("[ERROR] MACROCYCLE send failed - skipping it on both gloves"));
        }

        if (profiles.getDebugMode())
        {
            Serial.printf("[MACROCYCLE] Sent seq=%lu events=%u baseTime=%lu offset=%ld\n",
                          (unsigned long)macrocycle.sequenceId,
                          macrocycle.eventCount,
                          (unsigned long)(macrocycle.baseTime / 1000),
                          (long)mcCopy.clockOffset);
        }
    }
    else
    {
        g_skipLocalMacrocycle = true;
        Serial.println(F("[ERROR] Failed to serialize MACROCYCLE"));
    }
}

void onActivate(uint8_t finger, uint8_t amplitude)
{
    // When SECONDARY is connected, MACROCYCLE batching handles PRIMARY activation
    // scheduling via FreeRTOS motor task. Skip here to avoid duplicate activation.
    if (deviceRole == DeviceRole::PRIMARY && ble.isSecondaryConnected())
    {
        return;
    }

    // Standalone mode: activate local motor directly
    if (haptic.isEnabled(finger))
    {
        haptic.activate(finger, amplitude);
    }
}

void onDeactivate(uint8_t finger)
{
    // Deactivate local motor
    if (haptic.isEnabled(finger))
    {
        Serial.printf("[DEACTIVATE] Finger %d\n", finger);
        haptic.deactivate(finger);
    }
}

// =============================================================================
// LOCAL SCHEDULING CALLBACKS (FreeRTOS Motor Task)
// =============================================================================

void onScheduleActivation(uint64_t activateTimeUs, uint8_t finger, uint8_t amplitude,
                          uint16_t durationMs, uint16_t frequencyHz)
{
    // Enqueue activation to ActivationQueue for FreeRTOS motor task
    // This is called by TherapyEngine for each event in a macrocycle
    if (g_skipLocalMacrocycle)
    {
        return;
    }
    activationQueue.enqueue(activateTimeUs, finger, amplitude, durationMs, frequencyHz);
}

void onStartScheduling()
{
    // Signal motor task that events are ready
    // Motor task will wake and process events
    activationQueue.scheduleNext();
}

bool onIsSchedulingComplete()
{
    // Check if all scheduled activations have completed (activated and deactivated)
    return activationQueue.isComplete();
}

uint32_t onGetLeadTime()
{
    // Return adaptive lead time based on measured RTT + 3σ margin
    return syncProtocol.calculateAdaptiveLeadTime();
}

void onCycleComplete(uint32_t cycleCount)
{
    Serial.printf("[THERAPY] Cycle %lu complete\n", cycleCount);
}

void onMacrocycleStart(uint32_t macrocycleCount)
{
    // Recover any DRV2605 that reset since configuration (VBat brownout
    // leaves it in standby, silently ignoring the coming activations).
    // Round-robin single-chip probe; deferred to the loop task rather than
    // run inline because the first macrocycle-start callback fires from
    // startSession(), which on a phone- or sync-initiated start runs in the
    // BLE callback context. verifyAndHeal() blocks on I2C (and takes a
    // no-timeout I2C mutex); doing that in the nRF52 SoftDevice callback
    // starves the radio and drops the link mid-write. The deferred executor
    // runs it in the loop task, honouring verifyAndHeal()'s single-task
    // (loop-only) contract.
    deferredQueue.enqueue(DeferredWorkType::HAPTIC_HEAL);

    // Clock sync handled by main loop 1-second PING interval
    // No additional PING needed at macrocycle boundary

    // DEBUG flash: Trigger synchronized LED flash on both devices at macrocycle start
    if (profiles.getDebugMode())
    {
        if (deviceRole == DeviceRole::PRIMARY && ble.isSecondaryConnected())
        {
            char buffer[64];

            if (syncProtocol.isClockSyncValid())
            {
                // PTP SYNC MODE: Schedule flash at absolute time
                // Use adaptive lead time based on current RTT statistics
                uint32_t leadTimeUs = syncProtocol.calculateAdaptiveLeadTime();
                uint64_t flashTime = getMicros() + leadTimeUs;

                // The SECONDARY schedules the time it receives as-is, so send
                // it already converted to the SECONDARY's clock
                SyncCommand cmd = SyncCommand::createDebugFlashWithTime(
                    g_sequenceGenerator.next(), syncProtocol.primaryToLocalTime(flashTime));
                if (cmd.serialize(buffer, sizeof(buffer)))
                {
                    ble.sendToSecondary(buffer);
                }

                // NON-BLOCKING: Schedule local flash for later (checked in main loop)
                // Critical: We must NOT block here - the MACROCYCLE is sent after this
                // callback returns. Blocking delays MACROCYCLE transmission!
                // Use atomic write to prevent torn reads on 32-bit ARM
                atomicWrite64(&g_pendingFlashTime, flashTime);
                g_pendingFlashActive = true;
            }
            else
            {
                // LEGACY MODE: Use RTT/2 latency estimation
                SyncCommand cmd = SyncCommand::createDebugFlash(g_sequenceGenerator.next());
                if (cmd.serialize(buffer, sizeof(buffer)))
                {
                    ble.sendToSecondary(buffer);
                }

                // NON-BLOCKING: Schedule local flash for later (checked in main loop)
                uint32_t latencyUs = syncProtocol.getMeasuredLatency();
                if (latencyUs > 0)
                {
                    // Use atomic write to prevent torn reads on 32-bit ARM
                    atomicWrite64(&g_pendingFlashTime, getMicros() + latencyUs);
                    g_pendingFlashActive = true;
                }
                else
                {
                    triggerDebugFlash();  // No latency data, flash immediately
                }
            }
        }
        else
        {
            // Standalone or SECONDARY (for fallback debug testing)
            triggerDebugFlash();
        }
    }

    (void)macrocycleCount; // Suppress unused parameter warning
}

// =============================================================================
// THERAPY TEST FUNCTIONS
// =============================================================================

void startTherapyTest()
{
    if (therapy.isRunning())
    {
        Serial.println(F("[TEST] Therapy already running"));
        return;
    }

    // The motor queue can't hold a local test and the PRIMARY's macrocycles
    if (deviceRole == DeviceRole::SECONDARY && ble.isPrimaryConnected())
    {
        Serial.println(F("[TEST] Turn off the PRIMARY to test this glove"));
        return;
    }

    // Warn if sync not valid when SECONDARY is connected (timing may be off)
    if (deviceRole == DeviceRole::PRIMARY && ble.isSecondaryConnected() &&
        !syncProtocol.isClockSyncValid())
    {
        Serial.println(F("[WARN] Starting test with invalid sync - motors stay off until it is valid"));
    }

    // Get current profile
    const TherapyProfile *profile = profiles.getCurrentProfile();
    if (!profile)
    {
        Serial.println(F("[TEST] No profile loaded!"));
        return;
    }

    // Convert pattern type string to constant
    PatternType patternType = PatternType::RNDP;
    if (strcmp(profile->patternType, "sequential") == 0)
    {
        patternType = PatternType::SEQUENTIAL;
    }
    else if (strcmp(profile->patternType, "mirrored") == 0)
    {
        patternType = PatternType::MIRRORED;
    }

    // Test sessions use fixed duration, not profile duration
    uint32_t durationSec = TEST_DURATION_SEC;

    Serial.println(F("\n+============================================================+"));
    Serial.printf("|  STARTING %lu-SECOND TEST SESSION  (send STOP to end)      |\n", durationSec);
    Serial.printf("|  Profile: %-46s |\n", profile->name);
    Serial.printf("|  Pattern: %-4s | Jitter: %5.1f%% | Mirror: %-3s             |\n",
                  profile->patternType, profile->jitterPercent,
                  profile->mirrorPattern ? "ON" : "OFF");
    Serial.println(F("+============================================================+\n"));

    // Update state machine - abort if the transition is invalid so therapy
    // can never run with the FSM (and LED) disagreeing about the state
    if (!stateMachine.transition(StateTrigger::START_SESSION))
    {
        Serial.println(F("[TEST] Start aborted - state machine rejected START_SESSION"));
        return;
    }

    // Stop scanning during standalone test (SECONDARY only). After the check above:
    // a rejected TEST must leave the scanner running or the glove never relinks.
    if (deviceRole == DeviceRole::SECONDARY)
    {
        ble.setScannerAutoRestart(false); // Prevent health check from restarting
        ble.stopScanning();
        Serial.println(F("[TEST] Scanning paused for standalone test"));
    }

    // Notify SECONDARY of session start (enables pulsing LED on SECONDARY)
    if (deviceRole == DeviceRole::PRIMARY && ble.isSecondaryConnected())
    {
        SyncCommand cmd = SyncCommand::createStartSession(g_sequenceGenerator.next());
        char buffer[64];
        if (cmd.serialize(buffer, sizeof(buffer)))
        {
            ble.sendToSecondary(buffer);
        }
    }

    // Reset latency metrics for fresh measurements
    if (deviceRole == DeviceRole::PRIMARY)
    {
        syncProtocol.resetLatency();  // Clear EMA state for fresh warmup
    }

    // Start test session using profile settings (send STOP to end early)
    therapy.startSession(
        durationSec,
        patternType,
        profile->timeOnMs,
        profile->timeOffMs,
        profile->jitterPercent,
        profile->numFingers,
        profile->mirrorPattern,
        profile->amplitudeMin,
        profile->amplitudeMax,
        true);  // isTestMode = true
}

void stopTherapyTest()
{
    // On a SECONDARY following a PRIMARY session, therapy.isRunning() is false: only a
    // standalone test runs the engine there. Otherwise the SECONDARY plays
    // macrocycle-driven motor events with the FSM in RUNNING.
    // So don't gate the stop on isRunning() alone, or a serial "stop" would silently do
    // nothing while motors are active. Proceed whenever the engine OR the FSM is active.
    // (On a SECONDARY following a live PRIMARY session the next macrocycle resumes
    // playback; a durable stop must come from the PRIMARY/phone.)
    TherapyState st = stateMachine.getCurrentState();
    bool fsmActive = isActiveState(st);
    if (!therapy.isRunning() && !fsmActive)
    {
        Serial.println(F("[TEST] Therapy not running"));
        return;
    }

    Serial.println(F("\n+============================================================+"));
    Serial.println(F("|  STOPPING THERAPY TEST                                     |"));
    Serial.println(F("+============================================================+\n"));

    if (deviceRole == DeviceRole::PRIMARY)
    {
        stopSessionFromPrimary(SessionEndReason::STOPPED);
    }
    else
    {
        therapy.stop();
        safeMotorShutdown();
    }

    // Update state machine
    stateMachine.transition(StateTrigger::STOP_SESSION);
    stateMachine.transition(StateTrigger::STOPPED);

    // Resume scanning after a standalone test (SECONDARY only) — but only when not
    // connected. Scanning while connected to the PRIMARY causes scan-vs-sync radio
    // contention; if this stop was on a follower with the link still up, the PRIMARY
    // still owns the session and we must not scan.
    if (deviceRole == DeviceRole::SECONDARY && !ble.isPrimaryConnected())
    {
        Serial.println(F("[TEST] Resuming scanning..."));
        ble.setScannerAutoRestart(true); // Re-enable health check
        ble.startScanning(BLE_NAME);
    }
}

/**
 * @brief Auto-start therapy after boot window expires without phone connection
 *
 * Called when PRIMARY+SECONDARY are connected but phone doesn't connect
 * within 30 seconds. Starts therapy with current profile settings.
 */
void autoStartTherapy()
{
    if (deviceRole != DeviceRole::PRIMARY)
    {
        Serial.println(F("[AUTO] Auto-start only available on PRIMARY"));
        return;
    }

    if (therapy.isRunning())
    {
        Serial.println(F("[AUTO] Therapy already running"));
        return;
    }

    // Same gates as a phone SESSION_START. A retry can fire after the
    // SECONDARY dropped, so check the link again here.
    if (!ble.isSecondaryConnected())
    {
        Serial.println(F("[AUTO] SECONDARY not connected - not starting"));
        return;
    }

    if (const char *error = gloveErrorReply())
    {
        Serial.printf("[AUTO] %s - not starting\n", error);
        return;
    }

    if (!batteryAllowsSession())
    {
        Serial.println(F("[AUTO] Battery too low - not starting"));
        return;
    }

    // Check sync validity before starting therapy (SECONDARY must be synced)
    // After reconnection, sync requires 5 samples (~350ms at the acquire cadence)
    if (ble.isSecondaryConnected() && !syncProtocol.isClockSyncValid())
    {
        if (++g_autoStartRetryCount > 10)
        {
            // Give up waiting for sync after 10 seconds - start anyway; macrocycles
            // are skipped until sync is valid
            Serial.println(F("[AUTO] Sync not valid after 10s - starting therapy (motors stay off until it is valid)"));
            g_autoStartRetryCount = 0;
            // Fall through to start therapy
        }
        else
        {
            Serial.printf("[AUTO] Sync not valid (attempt %u/10) - retrying in 1 second\n", g_autoStartRetryCount);
            // Schedule retry in 1 second
            autoStartScheduled = true;
            autoStartTime = millis() + 1000;
            return;
        }
    }
    else
    {
        // Reset retry counter on successful sync or no SECONDARY connected
        g_autoStartRetryCount = 0;
    }

    // Get current profile
    const TherapyProfile *profile = profiles.getCurrentProfile();
    if (!profile)
    {
        // No profile loaded - fall back to built-in "regular_vcr" (boot default)
        Serial.println(F("[AUTO] No profile loaded - loading regular_vcr (boot default)"));
        profiles.loadProfileByName("regular_vcr");
        profile = profiles.getCurrentProfile();

        if (!profile)
        {
            Serial.println(F("[AUTO] ERROR: Failed to load fallback profile"));
            return;
        }
    }

    // Convert pattern type string to constant
    PatternType patternType = PatternType::RNDP;
    if (strcmp(profile->patternType, "sequential") == 0)
    {
        patternType = PatternType::SEQUENTIAL;
    }
    else if (strcmp(profile->patternType, "mirrored") == 0)
    {
        patternType = PatternType::MIRRORED;
    }

    uint32_t durationSec = profile->sessionDurationMin * 60;

    Serial.println(F("\n+============================================================+"));
    Serial.println(F("|  AUTO-STARTING THERAPY (no phone connected)                |"));
    Serial.printf("|  Profile: %-46s |\n", profile->name);
    Serial.printf("|  Duration: %d min | Pattern: %-4s | Jitter: %5.1f%%\n",
                  profile->sessionDurationMin, profile->patternType, profile->jitterPercent);
    Serial.println(F("+============================================================+\n"));

    // Update state machine - abort if the transition is invalid so therapy
    // can never run with the FSM (and LED) disagreeing about the state
    if (!stateMachine.transition(StateTrigger::START_SESSION))
    {
        Serial.println(F("[AUTO] Auto-start aborted - state machine rejected START_SESSION"));
        return;
    }

    // Notify SECONDARY of session start (enables pulsing LED on SECONDARY)
    if (ble.isSecondaryConnected())
    {
        SyncCommand cmd = SyncCommand::createStartSession(g_sequenceGenerator.next());
        char buffer[64];
        if (cmd.serialize(buffer, sizeof(buffer)))
        {
            ble.sendToSecondary(buffer);
        }
    }

    // Reset latency metrics for fresh measurements
    syncProtocol.resetLatency();  // Clear EMA state for fresh warmup

    // Start therapy session using profile settings
    therapy.startSession(
        durationSec,
        patternType,
        profile->timeOnMs,
        profile->timeOffMs,
        profile->jitterPercent,
        profile->numFingers,
        profile->mirrorPattern,
        profile->amplitudeMin,
        profile->amplitudeMax,
        false);  // isTestMode = false (phone/auto-started session)
}

// =============================================================================
// DEBUG FLASH (synchronized LED indicator at macrocycle start)
// =============================================================================

/**
 * @brief Trigger 200ms white LED flash for debug visualization
 *
 * Saves current LED state and flashes white for 200ms.
 * LED state is restored in loop() after flash duration.
 * Overrides THERAPY_LED_OFF setting for visibility.
 */
void triggerDebugFlash()
{
    // CRITICAL: Only save state if no flash is currently active
    // Otherwise, we'd save the WHITE flash state instead of the real LED state
    // (fixes double-trigger corruption when two flashes fire in quick succession)
    if (!debugFlashActive) {
        savedLedColor = led.getColor();
        savedLedPattern = led.getPattern();
    }

    // Flash WHITE (overrides THERAPY_LED_OFF)
    led.setPattern(Colors::WHITE, LEDPattern::SOLID);

    // Schedule restoration after 50ms (handled in loop())
    debugFlashEndTime = millis() + 50;
    debugFlashActive = true;

    if (profiles.getDebugMode())
    {
        Serial.println(F("[DEBUG] Flash triggered"));
    }
}

// =============================================================================
// PING/PONG LATENCY MEASUREMENT (PRIMARY only)
// =============================================================================

/**
 * @brief Send PING to SECONDARY to measure BLE latency and clock offset
 *
 * Uses PTP-style 4-timestamp protocol:
 * - T1: PRIMARY send time (stamped by BLE manager at SoftDevice handoff,
 *       reported via onTxStamped() — not captured here to avoid adding
 *       main-loop latency to every PTP sample)
 * - T2: SECONDARY receive time (returned in PONG)
 * - T3: SECONDARY send time (stamped by BLE manager at SoftDevice handoff)
 * - T4: PRIMARY receive time (recorded on PONG receipt)
 */
void sendPing()
{
    if (deviceRole != DeviceRole::PRIMARY || !ble.isSecondaryConnected())
    {
        return;
    }
    // T1 is stamped by the BLE manager at SoftDevice handoff and reported via
    // onTxStamped() - not here. Stamping at creation time added one main-loop
    // iteration of asymmetric delay to every PTP sample.
    // Return value intentionally ignored: not-connected is excluded by the guard
    // above, and a queue-full drop just defers this PTP sample one interval -
    // keepalive timeouts are driven by received traffic, not sent PINGs.
    ble.sendPingStamped(g_sequenceGenerator.next());
}

void onTxStamped(TxStampKind kind, uint32_t seqId, uint64_t txTimeUs)
{
    // Runs in main-loop context (processTxQueue via ble.update()), FreeRTOS
    // loop task (prio 1). The PONG handler runs in the BLE callback: on v2
    // Bluefruit's Callback task (prio 2), which can preempt this code; on v3
    // the NimBLE host task on the other core, which runs alongside it.
    // pingT1 and pingSeq must be published as ONE unit: a split update would
    // let the reader pair a stale PONG (matching the old pingSeq) with the
    // freshly written T1. The critical section (PRIMASK on v2, the shared
    // spinlock on v3) covers the triple, and the PONG handler reads T1 and
    // seq under the same lock. Per-store atomicity (atomicWrite64) is
    // insufficient here — the invariant spans variables.
    if (kind == TxStampKind::PING_T1)
    {
        PLATFORM_CRITICAL_ENTER();
        pingT1 = txTimeUs;
        pingStartTime = txTimeUs;
        pingSeq = seqId;
        PLATFORM_CRITICAL_EXIT();
    }
    // TxStampKind::PONG_T3 is intentionally ignored here: it only fires on
    // SECONDARY, where no T1 pairing state exists.
}

// =============================================================================
// STATE MACHINE CALLBACK
// =============================================================================

/**
 * @brief Set the LED from the therapy state and this glove's battery level
 *
 * | State              | Color  | Pattern       | Description                    |
 * |--------------------|--------|---------------|--------------------------------|
 * | IDLE               | Blue   | Breathe slow  | Calm, system ready             |
 * | CONNECTING         | Blue   | Fast blink    | Actively connecting            |
 * | READY              | Green  | Solid         | Connected, stable              |
 * | RUNNING            | Green  | Pulse slow    | Active therapy (off if set)    |
 * | PAUSED             | Yellow | Solid         | Session paused                 |
 * | STOPPING           | Yellow | Fast blink    | Winding down                   |
 * | ERROR              | Red    | Slow blink    | Error condition                |
 * | LOW_BATTERY        | Orange | Pulse slow    | Session running on low battery |
 * | CRITICAL_BATTERY   | Red    | Urgent blink  | Session stopped; charge it     |
 * | CONNECTION_LOST    | Purple | Fast blink    | BLE connection lost            |
 * | PHONE_DISCONNECTED | —      | As before     | Informational: the prior state |
 *
 * Battery overlay: a low battery turns IDLE, READY and RUNNING orange with the
 * state's own pattern (even with the therapy LED off). The other states keep
 * their color: they're brief or more urgent. A critical battery is red urgent
 * blink in every state. Orange slow blink stays "no role configured".
 */
/**
 * @brief Show a pattern for durationMs, then go back to whatever the LED
 *        would be showing by then.
 *
 * Shares the debug flash's save and restore: setLed() calls made meanwhile
 * change what comes back, and loop() restores it.
 */
void holdLed(const RGBColor &color, LEDPattern pattern, uint32_t durationMs)
{
    if (!debugFlashActive)
    {
        savedLedColor = led.getColor();
        savedLedPattern = led.getPattern();
    }
    led.setPattern(color, pattern);
    debugFlashEndTime = millis() + durationMs;
    debugFlashActive = true;
}

// During a debug flash or held pattern, update what it restores instead of the LED
static void setLed(const RGBColor &color, LEDPattern pattern)
{
    if (debugFlashActive)
    {
        savedLedColor = color;
        savedLedPattern = pattern;
        return;
    }
    led.setPattern(color, pattern);
}

void applyLed()
{
    TherapyState state = stateMachine.getCurrentState();
    if (state == TherapyState::PHONE_DISCONNECTED)
    {
        // Informational only: show the state it interrupted, so a session with
        // the phone away still turns orange
        state = stateMachine.getPreviousState();
    }
    if (g_battery.level == BatteryLevel::CRITICAL || state == TherapyState::CRITICAL_BATTERY)
    {
        setLed(Colors::RED, LEDPattern::BLINK_URGENT);
        return;
    }

    bool low = (g_battery.level == BatteryLevel::LOW_CHARGE);
    switch (state)
    {
    case TherapyState::IDLE:
        setLed(low ? Colors::ORANGE : Colors::BLUE, LEDPattern::BREATHE_SLOW);
        break;

    case TherapyState::CONNECTING:
        setLed(Colors::BLUE, LEDPattern::BLINK_CONNECT);
        break;

    case TherapyState::READY:
        setLed(low ? Colors::ORANGE : Colors::GREEN, LEDPattern::SOLID);
        break;

    case TherapyState::RUNNING:
    case TherapyState::LOW_BATTERY:
        if (low)
        {
            setLed(Colors::ORANGE, LEDPattern::PULSE_SLOW);
        }
        else
        {
            setLed(Colors::GREEN, profiles.getTherapyLedOff() ? LEDPattern::OFF : LEDPattern::PULSE_SLOW);
        }
        break;

    case TherapyState::PAUSED:
        setLed(Colors::YELLOW, LEDPattern::SOLID);
        break;

    case TherapyState::STOPPING:
        setLed(Colors::YELLOW, LEDPattern::BLINK_FAST);
        break;

    case TherapyState::ERROR:
        setLed(Colors::RED, LEDPattern::BLINK_SLOW);
        break;

    case TherapyState::CONNECTION_LOST:
        setLed(Colors::PURPLE, LEDPattern::BLINK_CONNECT);
        break;

    default:
        break;
    }
}

void onStateChange(const StateTransition &transition)
{
    applyLed();

    switch (transition.toState)
    {
    case TherapyState::ERROR:
        // Emergency stop on error
        haptic.emergencyStop();
        therapy.stop(SessionEndReason::ERROR);
        // emergencyStop() leaves queued macrocycle events that would buzz again;
        // the loop's safety shutdown clears the queues
        if (safetyShutdownSema)
        {
            xSemaphoreGive(safetyShutdownSema);
        }
        break;

    case TherapyState::CRITICAL_BATTERY:
        // Emergency stop on critical battery
        haptic.emergencyStop();
        therapy.stop(SessionEndReason::BATTERY);
        // emergencyStop() leaves queued macrocycle events that would buzz again;
        // the loop's safety shutdown clears the queues
        if (safetyShutdownSema)
        {
            xSemaphoreGive(safetyShutdownSema);
        }
        break;

    case TherapyState::CONNECTION_LOST:
        // Start the purple-indication window; loop() demotes to IDLE after
        // CONNECTION_LOST_TIMEOUT_MS if the peer hasn't reconnected
        g_connectionLostAt = millis();
        // Stop therapy on connection loss
        if (therapy.isRunning())
        {
            therapy.stop(SessionEndReason::CONNECTION_LOST);
        }
        // No motor stop here: this can run on the BLE callback (onBLEDisconnect),
        // where I2C isn't allowed. onBLEDisconnect gives safetyShutdownSema and
        // handleKeepaliveTimeout calls safeMotorShutdown() first, so loop() stops
        // the motors either way.
        break;

    default:
        break;
    }
}

// =============================================================================
// MENU CONTROLLER CALLBACK
// =============================================================================

void onMenuSendResponse(const char *response)
{
    // Send response to phone (or whoever sent the command)
    if (ble.isPhoneConnected())
    {
        ble.sendToPhone(response);
    }
}

// Phone SESSION_STOP (runs in loop(): menu commands are deferred there)
void stopSessionFromPhone()
{
    stopSessionFromPrimary(SessionEndReason::STOPPED);
}

// Menu-initiated reboot (PROFILE_LOAD, RESTART). The handler queues
// STATUS:REBOOTING and then calls this from the same loop iteration, so
// without draining here the reply never left the TX queue and the app sat
// out a command timeout plus a supervision timeout before reconnecting.
void restartAfterTxDrain()
{
    uint32_t start = millis();
    while (ble.hasPendingTx() && millis() - start < 300)
    {
        ble.update();
        delay(5);
    }
    delay(100); // queued packets go out on the next connection events
    ble.disconnectAll();
    delay(100);
    resetDevice();
}

// Reboot, saving the summary first: a stop just before a reboot never reaches loop()'s save
void resetDevice()
{
    therapy.persistLastSession();
    platformSystemReset();
}

// Gate for a phone SESSION_START while the SECONDARY is connected. Same
// fallback as autoStartTherapy(): if sync still hasn't
// converged SYNC_START_FALLBACK_MS after the glove connected (noisy RF,
// every PONG over the RTT quality threshold), start anyway rather than
// refuse until a glove is power-cycled.
bool phoneStartSyncReady()
{
    if (syncProtocol.isClockSyncValid())
    {
        return true;
    }
    if (millis() - g_secondaryConnectedAt >= SYNC_START_FALLBACK_MS)
    {
        Serial.println(F("[SYNC] Not valid after fallback window - starting phone session (motors stay off until it is valid)"));
        return true;
    }
    return false;
}

void onMenuSendToSecondary(const char *message)
{
    if (ble.isSecondaryConnected())
    {
        ble.sendToSecondary(message);
    }
}

// =============================================================================
// BLE EVENT CALLBACK (PHY Change Detection)
// =============================================================================

#if defined(BOARD_BLUEBUZZAH_NRF52)
/**
 * @brief BLE event callback: TX gate credits, link-parameter log, PHY change detection
 *
 * Runs on Bluefruit's BLE task, which holds the only event-callback slot, so
 * BLEManager's SoftDevice handling is chained from here. No I2C.
 * When PHY upgrades from 1M to 2M, RTT changes significantly (~20ms to ~10-15ms).
 * This callback detects the transition so main loop can reset RTT statistics.
 * (NimBLE requests 2M at connect time before sync traffic starts, so the
 * RTT-reset hook is not needed on the ESP32 backend.)
 */
void onBLEEvent(ble_evt_t* evt)
{
    ble.onSoftDeviceEvent(evt);

    if (evt->header.evt_id != BLE_GAP_EVT_PHY_UPDATE) return;

    ble_gap_evt_phy_update_t* phy = &evt->evt.gap_evt.params.phy_update;
    if (phy->status != BLE_HCI_STATUS_CODE_SUCCESS) return;

    // Only the glove link's PHY affects sync RTT; a phone PHY change must
    // not reset the glove statistics. Filter the phone out rather than
    // matching the glove: on the PRIMARY the glove link is still UNKNOWN
    // when its post-connect PHY update lands.
    if (evt->evt.gap_evt.conn_handle == ble.getPhoneHandle()) return;

    g_newPhy = phy->tx_phy;
    g_phyChangeDetected = true;
}
#endif

// =============================================================================
// SECONDARY KEEPALIVE TIMEOUT HANDLER
// =============================================================================

void handleKeepaliveTimeout()
{
    Serial.println(F("[WARN] Keepalive timeout - PRIMARY connection lost"));

    // 1. Safety first - stop therapy and all motors immediately
    safeMotorShutdown(SessionEndReason::CONNECTION_LOST);

    // 2. Update state machine (LED handled by onStateChange callback)
    stateMachine.transition(StateTrigger::DISCONNECTED);

    // 3. Restart scanning immediately. No blocking retry wait here: scanning
    // is off at this point so nothing could reconnect during it, and delay()
    // in loop() context starves serial commands, BLE housekeeping, and
    // deferred work for 6s (broke deploy.py role configuration).
    // The FSM stays in CONNECTION_LOST (purple blink) - the same end state as
    // the BLE-level disconnect path - until loop() demotes it to IDLE after
    // CONNECTION_LOST_TIMEOUT_MS without a reconnect.
    Serial.println(F("[RECOVERY] Connection lost - resuming scan for PRIMARY"));
    lastKeepaliveReceived = 0; // Reset for next session
    ble.startScanning(BLE_NAME);
}

// =============================================================================
// SERIAL-ONLY COMMANDS
// =============================================================================

void handleSerialCommand(const char *command)
{
    // SET_ROLE - one-time device configuration (serial only for security)
    if (strncmp(command, "SET_ROLE:", 9) == 0)
    {
        const char *roleStr = command + 9;
        if (strcasecmp(roleStr, "PRIMARY") == 0)
        {
            profiles.setDeviceRole(DeviceRole::PRIMARY);
            profiles.saveSettings();
            safeMotorShutdown(); // Ensure motors off before reset
            Serial.println(F("[CONFIG] Role set to PRIMARY - restarting..."));
            Serial.flush();
            delay(100);
            resetDevice();
        }
        else if (strcasecmp(roleStr, "SECONDARY") == 0)
        {
            profiles.setDeviceRole(DeviceRole::SECONDARY);
            profiles.saveSettings();
            safeMotorShutdown(); // Ensure motors off before reset
            Serial.println(F("[CONFIG] Role set to SECONDARY - restarting..."));
            Serial.flush();
            delay(100);
            resetDevice();
        }
        else
        {
            Serial.println(F("[ERROR] Invalid role. Use: SET_ROLE:PRIMARY or SET_ROLE:SECONDARY"));
        }
        return;
    }

    // GET_ROLE - query current device role
    if (strcmp(command, "GET_ROLE") == 0)
    {
        Serial.printf("[CONFIG] Current role: %s\n", deviceRoleToString(deviceRole));
        return;
    }

    // MOTOR_DIAG - assembly QA: buzz every channel + supply reset canary
    if (strcmp(command, "MOTOR_DIAG") == 0)
    {
        // Stop through the state machine (not just therapy.stop()) so the
        // FSM and LED reflect reality and auto-start can't fire mid-diag
        if (therapy.isRunning())
        {
            // Tell the SECONDARY before the blocking diagnostic below
            if (deviceRole == DeviceRole::PRIMARY)
            {
                stopSessionFromPrimary(SessionEndReason::STOPPED);
            }
            else
            {
                therapy.stop();
            }
            stateMachine.transition(StateTrigger::STOP_SESSION);
            stateMachine.transition(StateTrigger::STOPPED);
        }
        safeMotorShutdown();
        LoopWatchdogPause watchdogPause;  // sweep takes ~4.3s
        haptic.diagSweep();
        return;
    }

    // MOTOR_PRESENT - assembly QA: open-load probe of every motor port
    if (strcmp(command, "MOTOR_PRESENT") == 0)
    {
        if (therapy.isRunning())
        {
            // Tell the SECONDARY before the blocking diagnostic below
            if (deviceRole == DeviceRole::PRIMARY)
            {
                stopSessionFromPrimary(SessionEndReason::STOPPED);
            }
            else
            {
                therapy.stop();
            }
            stateMachine.transition(StateTrigger::STOP_SESSION);
            stateMachine.transition(StateTrigger::STOPPED);
        }
        safeMotorShutdown();
        LoopWatchdogPause watchdogPause;  // ~0.4s per port
        haptic.probeMotorPresence();  // refreshes the motor check (INFO MOTP on v3); patterns keep the boot thumb decision
#if defined(BOARD_PENTABUZZER_ESP32S3)
        if (deviceRole == DeviceRole::SECONDARY && ble.isPrimaryConnected())
        {
            sendMotorStatusToPrimary();  // keep the PRIMARY's INFO MOTS current
        }
#endif
        return;
    }

    // MOTOR_TEST:<n> - assembly QA: drive finger n for 2s at full amplitude
    if (strncmp(command, "MOTOR_TEST:", 11) == 0)
    {
        const char *arg = command + 11;
        if (*arg < '0' || *arg > '9')
        {
            Serial.println(F("[DIAG] Usage: MOTOR_TEST:<n> where n is a finger (0 = index)"));
            return;
        }
        int n = atoi(arg);
        if (therapy.isRunning())
        {
            // Tell the SECONDARY before the blocking diagnostic below
            if (deviceRole == DeviceRole::PRIMARY)
            {
                stopSessionFromPrimary(SessionEndReason::STOPPED);
            }
            else
            {
                therapy.stop();
            }
            stateMachine.transition(StateTrigger::STOP_SESSION);
            stateMachine.transition(StateTrigger::STOPPED);
        }
        safeMotorShutdown();
        haptic.diagDriveOne((uint8_t)n);
        return;
    }

    // GET_VER - query firmware version
    if (strcmp(command, "GET_VER") == 0)
    {
        Serial.printf("VER:%s\n", FIRMWARE_VERSION);
        return;
    }

    // SET_PROFILE - change default therapy profile (persisted)
    if (strncmp(command, "SET_PROFILE:", 12) == 0)
    {
        const char *profileStr = command + 12;
        const char *internalName = nullptr;

        // Map user-friendly names to internal profile names
        if (strcasecmp(profileStr, "REGULAR") == 0)
        {
            internalName = "regular_vcr";
        }
        else if (strcasecmp(profileStr, "NOISY") == 0)
        {
            internalName = "noisy_vcr";
        }
        else if (strcasecmp(profileStr, "HYBRID") == 0)
        {
            internalName = "hybrid_vcr";
        }
        else if (strcasecmp(profileStr, "GENTLE") == 0)
        {
            internalName = "gentle";
        }

        if (internalName && profiles.loadProfileByName(internalName))
        {
            profiles.saveSettings();

            // Stop any active therapy session before rebooting
            therapy.stop();
            safeMotorShutdown();
            stateMachine.transition(StateTrigger::STOP_SESSION);

            Serial.printf("[CONFIG] Profile set to %s - restarting...\n", profileStr);
            Serial.flush();
            delay(100);
            resetDevice();
        }
        else
        {
            Serial.println(F("[ERROR] Invalid profile. Use: SET_PROFILE:REGULAR, NOISY, HYBRID, or GENTLE"));
        }
        return;
    }

    // GET_PROFILE - query current profile
    if (strcmp(command, "GET_PROFILE") == 0)
    {
        const char *name = profiles.getCurrentProfileName();
        // Map internal name back to user-friendly name for output
        const char *displayName = name;
        if (strcasecmp(name, "regular_vcr") == 0)
            displayName = "REGULAR";
        else if (strcasecmp(name, "noisy_vcr") == 0)
            displayName = "NOISY";
        else if (strcasecmp(name, "hybrid_vcr") == 0)
            displayName = "HYBRID";
        else if (strcasecmp(name, "gentle") == 0)
            displayName = "GENTLE";

        Serial.printf("PROFILE:%s\n", displayName);
        return;
    }

    // =========================================================================
    // LATENCY METRICS COMMANDS
    // =========================================================================

    // LATENCY_ON - Enable latency metrics (aggregated mode)
    if (strcmp(command, "LATENCY_ON") == 0)
    {
        latencyMetrics.enable(false);
        return;
    }

    // LATENCY_ON_VERBOSE - Enable latency metrics with per-buzz logging
    if (strcmp(command, "LATENCY_ON_VERBOSE") == 0)
    {
        latencyMetrics.enable(true);
        return;
    }

    // LATENCY_OFF - Disable latency metrics
    if (strcmp(command, "LATENCY_OFF") == 0)
    {
        latencyMetrics.disable();
        return;
    }

    // GET_LATENCY - Print current latency metrics report
    if (strcmp(command, "GET_LATENCY") == 0)
    {
        latencyMetrics.printReport();
        return;
    }

    // RESET_LATENCY - Reset all latency metrics
    if (strcmp(command, "RESET_LATENCY") == 0)
    {
        latencyMetrics.reset();
        Serial.println(F("[LATENCY] Metrics reset"));
        return;
    }

    // GET_CLOCK_SYNC - Print PTP clock synchronization status
    if (strcmp(command, "GET_CLOCK_SYNC") == 0)
    {
        Serial.println(F("=== PTP Clock Synchronization Status ==="));
        Serial.printf("Valid: %s\n", syncProtocol.isClockSyncValid() ? "YES" : "NO");
        Serial.printf("Offset samples: %u\n", syncProtocol.getOffsetSampleCount());
        Serial.printf("Median offset: %ld us\n", (long)syncProtocol.getMedianOffset());
        Serial.printf("Corrected offset: %ld us\n", (long)syncProtocol.getCorrectedOffset());
        Serial.printf("RTT samples: %u\n", syncProtocol.getSampleCount());
        Serial.printf("RTT smoothed: %lu us (avg RTT %lu us)\n",
                      (unsigned long)syncProtocol.getMeasuredLatency(),
                      (unsigned long)syncProtocol.getAverageRTT());
        Serial.printf("RTT variance: %lu us\n", (unsigned long)syncProtocol.getRTTVariance());
        Serial.printf("RTT raw: %lu us\n", (unsigned long)syncProtocol.getRawLatency());
        Serial.printf("Adaptive lead time: %lu us\n", (unsigned long)syncProtocol.calculateAdaptiveLeadTime());
        Serial.printf("Time since sync: %lu ms\n", (unsigned long)syncProtocol.getTimeSinceSync());
        Serial.println(F("========================================="));
        return;
    }

    // GET_SYNC_STATS - Enhanced sync statistics (alias for GET_CLOCK_SYNC with better formatting)
    if (strcmp(command, "GET_SYNC_STATS") == 0)
    {
        Serial.println(F("\n========== SYNC STATISTICS =========="));
        Serial.printf("Device Role: %s\n", deviceRole == DeviceRole::PRIMARY ? "PRIMARY" : "SECONDARY");
        Serial.println(F("-------------------------------------"));

        // Clock Sync Status
        Serial.printf("Clock Sync Valid: %s\n", syncProtocol.isClockSyncValid() ? "YES" : "NO");
        Serial.printf("Offset (corrected): %+ld μs\n", (long)syncProtocol.getCorrectedOffset());
        Serial.printf("Offset (median):    %+ld μs\n", (long)syncProtocol.getMedianOffset());
        Serial.printf("Offset Samples:     %u/%u\n", syncProtocol.getOffsetSampleCount(), 10);
        Serial.println(F("-------------------------------------"));

        // RTT Statistics
        Serial.printf("RTT (smoothed):     %lu μs\n", (unsigned long)syncProtocol.getAverageRTT());
        Serial.printf("RTT (raw/last):     %lu μs\n", (unsigned long)(syncProtocol.getRawLatency() * 2));
        Serial.printf("RTT Variance:       %lu μs\n", (unsigned long)syncProtocol.getRTTVariance());
        Serial.printf("RTT Samples:        %u\n", syncProtocol.getSampleCount());
        Serial.printf("One-way Latency:    %lu μs\n", (unsigned long)syncProtocol.getMeasuredLatency());
        Serial.println(F("-------------------------------------"));

        // Adaptive Lead Time
        Serial.printf("Adaptive Lead Time: %lu μs (%.2f ms)\n",
                      (unsigned long)syncProtocol.calculateAdaptiveLeadTime(),
                      static_cast<float>(syncProtocol.calculateAdaptiveLeadTime()) / 1000.0f);
        Serial.printf("Time Since Sync:    %lu ms\n", (unsigned long)syncProtocol.getTimeSinceSync());
        Serial.println(F("=====================================\n"));
        return;
    }

    // RESET_CLOCK_SYNC - Reset PTP clock synchronization (idle keepalive will re-establish sync)
    if (strcmp(command, "RESET_CLOCK_SYNC") == 0)
    {
        syncProtocol.resetClockSync();
        syncProtocol.resetLatency();
        Serial.println(F("[SYNC] Reset complete - idle keepalive will re-establish sync"));
        return;
    }

    // =========================================================================

    // FACTORY_RESET - delete settings file and reboot
    if (strcmp(command, "FACTORY_RESET") == 0)
    {
        Serial.println(F("[CONFIG] Factory reset - deleting settings..."));
        if (fsb::removeFile(SETTINGS_FILE))
        {
            Serial.println(F("[CONFIG] Settings deleted successfully"));
        }
        else
        {
            Serial.println(F("[CONFIG] No settings file to delete"));
        }
        if (fsb::removeFile(CUSTOM_OVERRIDE_FILE))
        {
            Serial.println(F("[CONFIG] Custom override deleted"));
        }
        safeMotorShutdown(); // Ensure motors off before reset
        therapy.clearLastSession(); // the next user must not see this one's session
        Serial.println(F("[CONFIG] Rebooting..."));
        Serial.flush();
        delay(100);
        platformSystemReset();
        return;
    }

    // REBOOT - restart the device
    if (strcmp(command, "REBOOT") == 0)
    {
        safeMotorShutdown(); // Ensure motors off before reset
        Serial.println(F("[CONFIG] Rebooting..."));
        Serial.flush();
        delay(100);
        resetDevice();
        return;
    }

    // Not a serial-only command, pass to regular BLE message handler
    // Use current time as timestamp for serial commands (less critical for serial)
    onBLEMessage(0, command, getMicros());
}
