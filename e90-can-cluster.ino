#include "config.h"
#include <Arduino.h>
#include "types.h"
#include "serial.h"
#include "pc_printf.h"
#include "ad5272_ambient.h"
#include "can_adapter.h"

/*
    See config.h for options!
*/

// Ambient temperature emulation with AD5272 digital potentiometer
#if defined(USE_AD5272_AMBIENT)
    #include "ad5272_ambient.h"
    AD5272Ambient ambientTemp;
#endif

// State
STimers s_timers;
SRefueling s_refueling;
SInput s_input;

bool canSendIgnitionFrame() {
    const uint32_t ID = 0x130;
    static uint8_t counter_on = 0xE2;
    static uint8_t byte0 = 0x00;

    if (s_input.engine_running) {
        byte0 = 0x45;
    } else if (s_input.ignition >= IG_ON) {
       byte0 = 0x55;
    } else if (s_input.ignition == IG_ACCESSORY) {
        byte0 = 0x41;
    } else {
        byte0 = 0x00;
    }

    uint8_t data[8] = {byte0, 0x42, 0x69, 0x8F, counter_on++, 0, 0, 0};
    canSend(ID, data);
    return true;
}

bool canSendRPM() {
    const uint32_t ID = 0x0AA;
    uint16_t rpm_val = s_input.rpm * 4;
    uint8_t data[8] = {0x5F, 0x59, 0xFF, 0x00,
                       (uint8_t)(rpm_val & 0xFF), (uint8_t)(rpm_val >> 8),
                       0x80, 0x99};
    canSend(ID, data);
    return true;
}

inline uint16_t speedIncrement(uint16_t speed_kmh_x10, uint32_t calibration) {
    // Keep the increments in accumulator to avoid losing precision to rounding every cycle
    static uint32_t accumulator = 0;
    accumulator += (uint32_t)speed_kmh_x10 * (1360 - calibration);
    uint16_t result = accumulator / 10000;
    accumulator %= 10000;
    return result;
}

bool canSendSpeed() {
    const uint32_t ID = 0x1A6;
    static uint16_t last_speed_counter = 0;
    static uint16_t last_tick_counter = 0;

    uint16_t speed_increment = speedIncrement(s_input.speed, SPEED_CALIBRATION);
    uint16_t current_speed_counter = speed_increment + last_speed_counter;

    uint8_t low = current_speed_counter & 0xFF;
    uint8_t high = current_speed_counter >> 8;

    uint16_t tick_counter = last_tick_counter + 400;

    uint8_t frame[8] = {
        low, high,
        low, high,
        low, high,
        (uint8_t)(tick_counter & 0xFF),
        (uint8_t)(0xF0 | ((tick_counter >> 8) & 0x0F))
    };

    canSend(ID, frame);
    last_speed_counter = current_speed_counter;
    last_tick_counter = tick_counter;
    return true;
}

bool canSendLights() {
    const uint32_t ID = 0x21A;
    static uint8_t frame[8] = {0x00, 0x00, 0xF7, 0, 0, 0, 0, 0};
    static uint8_t last_value = 0xFF;
    static bool last_assist = false;
    static uint8_t counter = 0;
    counter++;

    uint8_t lights = 0;
    if (s_input.light_lowbeam || s_input.light_highbeam) lights |= L_BACKLIGHT;
    if (s_input.light_fog) lights |= L_DIP;
    if (s_input.light_highbeam) lights |= L_MAIN;
    if (s_input.light_fog) lights |= L_FOG;

    // Byte 2 bits 3-2: high beam assistant 01 = off, 10 = active (symbol,
    // needs FLA_VERBAUT coded in the cluster). The other bits stay as in the car.
    bool assist = s_input.light_high_beam_assist;

    // Emit on change or otherwise every ~5 s
    if (lights != last_value || assist != last_assist || counter % 100 == 0) {
        last_value = lights;
        last_assist = assist;
        counter = 0;
        frame[0] = lights;
        frame[2] = assist ? 0xFB : 0xF7;
        canSend(ID, frame);
        return true;
    }
    return false;
}

bool canSendIndicator() {
    const uint32_t ID = 0x1F6;
    uint8_t frame[8] = {0x80, 0xF0, 0, 0, 0, 0, 0, 0};

    switch (s_input.indicator_state) {
        case I_LEFT:    frame[0] = 0x91; break;
        case I_RIGHT:   frame[0] = 0xA1; break;
        case I_HAZZARD: frame[0] = 0xB1; break;
        case I_OFF:
        default:        frame[0] = 0x80; break;
    }
    canSend(ID, frame);
    return true;
}

bool canSendSteeringWheel() {
    const uint32_t ID = 0x0C4;
    static uint8_t frame[8] = {0x83, 0xFD, 0xFC, 0x00, 0x00, 0xFF, 0xF1, 0x00};
    frame[1] = 0; frame[2] = 0;
    canSend(ID, frame);
    return true;
}

bool canSendAbs() {
    const uint32_t ID = 0x19E;
    static uint8_t counter = 0;

    uint8_t frame[8] = {
        0x00, 0xE0, 0x00, 0xFC, 0xCC, 0x00, 0x00, 0x00
    };

    // Byte 2 rotation (high nibble cycles, low nibble is always 0x03)
    uint8_t rotate_nibble = (counter % 3) << 4;
    frame[2] = rotate_nibble | 0x03;
    frame[5] = 0x00;
    frame[6] = 0x00;
    frame[7] = counter++;

    canSend(ID, frame);
    return true;
}

bool canSendEngineTempAndFuelInjection() {
    const uint32_t ID = 0x1D0;
    static uint8_t frame[8] = {0x8B, 0xFF, 0x00, 0xCD, 0x00, 0x00, 0xCD, 0xA8};
    const uint8_t engine_run_state = s_input.engine_running ? 0x2 : 0x0;  // 0x0 = off, 0x1 = starting, 0x2 = running, 0x3 = invalid
    static uint16_t fuel_injection_total = 0;

    frame[0] = s_input.water_temp + 48;
    frame[1] = s_input.oil_temp + 48;

    // Update alive counter (lower 4 bits)
    static uint8_t alive_counter = 0;
    alive_counter = (alive_counter + 1) & 0x0F;

    // Encode engine_run_state into bits 4–5, preserve upper/lower bits
    frame[2] = alive_counter;
    frame[2] |= (engine_run_state & 0x03) << 4; // bits 4–5

    // Value is cumulative fuel injected in 100 ms cycles (account the speed error and tiny inaccuracy by calibration)
    fuel_injection_total += ((uint32_t)s_input.fuel_injection * (1000 - SPEED_CALIBRATION + 28)) / 1000;

    frame[4] = fuel_injection_total & 0xFF;
    frame[5] = (fuel_injection_total >> 8) & 0xFF;

    canSend(ID, frame);
    return true;
}

bool canSendAbsCounter() {
    const uint32_t ID = 0x0C0;
    static uint8_t frame[8] = {0xF0, 0xFF, 0, 0, 0, 0, 0, 0};
    canSend(ID, frame);
    frame[0] = ((frame[0] + 1) | 0xF0);
    return true;
}

bool canSendAirbagCounter() {
    const uint32_t ID = 0x0D7;
    static uint8_t frame[8] = {0xC3, 0xFF, 0, 0, 0, 0, 0, 0};
    canSend(ID, frame);
    frame[0]++;
    return true;
}

// https://github.com/HeinrichG-V12/E65_ReverseEngineering/blob/main/docs/0x1A0.md
bool canSendVehicleDynamics() {
    const uint32_t ID = 0x1A0;

    // Moving forward, backward not supported yet but it doesn't seem to be important
    uint16_t v_veh_raw = (uint16_t)s_input.speed;
    uint8_t st_veh_dvco = s_input.speed >= 10 ? 1 : 0;
    float acc_long = 0.f;       // m/s²
    float acc_lat  = 0.f;       // m/s²
    float yaw_rate = 0.f;       // deg/s

    int16_t acc_long_raw = (int16_t)(acc_long / 0.025f);
    int16_t acc_lat_raw  = (int16_t)(acc_lat  / 0.025f);
    int16_t yaw_rate_raw = (int16_t)(yaw_rate / 0.05f);

    uint8_t frame[8] = {0};

    frame[0] = v_veh_raw & 0xFF;
    frame[1] = ((v_veh_raw >> 8) & 0x0F) | ((st_veh_dvco & 0x07) << 4) | 0x80;
    frame[2] = acc_long_raw & 0xFF;
    frame[3] = ((acc_long_raw >> 8) & 0x0F) | ((acc_lat_raw & 0x0F) << 4);
    frame[4] = (acc_lat_raw >> 4) & 0xFF;
    frame[5] = yaw_rate_raw & 0xFF;
    uint8_t aliv = ((millis() % 300) * 16 / 300) & 0x0F;
    frame[6] = ((yaw_rate_raw >> 8) & 0x0F) | (aliv << 4);

    uint16_t sum = 0x00A0;
    for (uint8_t i = 0; i < 7; i++) {
        sum += frame[i];
    }
    frame[7] = (uint8_t)(sum + (sum >> 8) + 0x01);

    canSend(ID, frame);
    return true;
}

FuelLevelPoint fuelTableLeft[] = {
    {1.00f, 9700},
    {0.875f, 8200},
    {0.75f, 6250},
    {0.50f, 3600},
    {0.25f, 1950},
    {0.00f,  625}
};

FuelLevelPoint fuelTableRight[] = {
    {1.00f, 8400},
    {0.875f, 5400},
    {0.75f, 4600},
    {0.50f, 3350},
    {0.25f, 2200},
    {0.00f, 950}
};

// This is bit heavy floating point calculation but fine for now
uint16_t interpolateFuel(float percent, struct FuelLevelPoint table[], int size) {
    for (int i = 0; i < size - 1; ++i) {
        if (percent >= table[i + 1].fuel_percent) {
            float range = table[i].fuel_percent - table[i + 1].fuel_percent;
            float alpha = (percent - table[i + 1].fuel_percent) / range;
            return (uint16_t)(table[i + 1].meter_level +
                              alpha * (table[i].meter_level - table[i + 1].meter_level));
        }
    }

    return table[size - 1].meter_level; // fallback for <0%
}

inline float currentFuelToFloat() {
    return (float)s_input.fuel / 1000.f;
}

bool canSendFuel() {
    const uint32_t ID = 0x349;
    static uint8_t frame[8] = {0};
    static float previousFuel = currentFuelToFloat();

    const float maxDeltaRatePerSecond = 0.015f;
    const float callIntervalSeconds = 0.2f;
    const float maxDelta = maxDeltaRatePerSecond * callIntervalSeconds;

    float fuel = currentFuelToFloat();
    if (fuel > 1.0f) fuel = 1.0f;
    if (fuel < 0.0f) fuel = 0.0f;

    float delta = fuel - previousFuel;

    if (delta > maxDelta) {
        fuel = previousFuel + maxDelta;
        s_refueling.counter = s_refueling.counterCycles;
        digitalWrite(REFUELING_LED_PIN, HIGH);
    } else if (delta < -maxDelta) {
        fuel = previousFuel - maxDelta;
        s_refueling.counter = s_refueling.counterCycles;
        digitalWrite(REFUELING_LED_PIN, HIGH);
    }

    previousFuel = fuel;

    // Fuel gauge is not linear so match it here
    uint16_t levelLeft = interpolateFuel(fuel, fuelTableLeft, sizeof(fuelTableLeft) / sizeof(fuelTableLeft[0]));

    frame[0] = levelLeft & 0xFF;
    frame[1] = (levelLeft >> 8);

    // There are two sensors
    uint16_t levelRight = interpolateFuel(fuel, fuelTableRight, sizeof(fuelTableRight) / sizeof(fuelTableRight[0]));

    frame[2] = levelRight & 0xFF;
    frame[3] = (levelRight >> 8);

    canSend(ID, frame);
    return true;
}

bool canSendHandbrake() {
    const uint32_t ID = 0x34F;
    static uint8_t frame[8] = {0xFE, 0xFF, 0, 0, 0, 0, 0, 0};
    static bool last_value = false;
    static uint8_t counter = 0;
    counter++;

    // Emit on change or otherwise every ~5 s
    if (s_input.handbrake != last_value || counter % 100 == 0) {
        last_value = s_input.handbrake;
        counter = 0;
        frame[0] = s_input.handbrake ? 0xFE : 0xFD;
        canSend(ID, frame);
        return true;
    }
    return false;
}

bool canSendTime() {
    const uint32_t ID = 0x39E;
    uint8_t data[8] = {
        s_input.time_hour,
        s_input.time_minute,
        s_input.time_second,
        s_input.time_day,
        (uint8_t)((s_input.time_month << 4) | 0x0F),
        (uint8_t)s_input.time_year,
        (uint8_t)(s_input.time_year >> 8),
        0xF2
    };
    canSend(ID, data);
    return true;
}

bool canSendDmeStatus() {
    const uint32_t ID = 0x12F;
    uint8_t frame[8] = {0x3F, 0x00, 0x00, 0x00, 0x00, 0x40, 0x01, 0x00};
    canSend(ID, frame);
    return true;
}

void canSendErrorLight(uint16_t light_id, bool enable) {
    const uint32_t ID = 0x592;
    const uint8_t ON = 0x31;
    const uint8_t OFF = 0x30;

    uint8_t frame[] = {
        0x40,
        static_cast<uint8_t>(light_id & 0xFF),
        static_cast<uint8_t>((light_id >> 8) & 0xFF),
        enable ? ON : OFF,
        0xFF, 0xFF, 0xFF, 0xFF
    };
    canSend(ID, frame);
}

bool canSuppressService() {
    canSendErrorLight(SERVICE_LIGHT, false);
    return true;
}

bool canSuppressSos() {
    const uint32_t ID = 0x0C1;
    static uint8_t frame[8] = {0xF0, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    canSend(ID, frame);
    frame[0] = ((frame[0] + 1) | 0xF0);
    return true;
}

// Shift indicator up arrow with the next gear, from the game's shift light. Manual cars only:
// needs GETRIEBE_ART handschalter, SCHALT_PKT_BC aktiv and SCHALT_HINW_ID_MONITOR aktiv.
// Byte 0 high nibble: gear, byte 1: 1 = down, 2 = up
bool canSendShiftIndicator() {
    uint8_t frame[8] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    uint8_t gear = (uint8_t)s_input.explicitGear;
    if (s_input.light_shift && s_input.currentGear == DRIVE && gear != NONE && gear < NUMBER_OF_GEARS) {
        frame[0] = (uint8_t)((gear + 1) << 4);
        frame[1] = 0x02;
    }
    canSend(0x2F3, frame);
    return true;
}

bool canSendGearboxData() {
    const uint32_t ID = 0x1D2;

    // Byte 0 – Automatic gear
    uint8_t byte0 = 0x00;
    switch (s_input.currentGear) {
        case PARK:    byte0 = 0xE1; break;
        case REVERSE: byte0 = 0xD2; break;
        case NEUTRAL: byte0 = 0xB4; break;
        case DRIVE:   byte0 = 0x78; break;
    }

    // Byte 1 – Explicit gear selection like "D1", "S1" or "M1" depending on the mode
    uint8_t byte1 = 0x0F;
    if (s_input.explicitGear != NONE && s_input.mode != AUTOMATIC
#if !defined(GEAR_EXPLICIT_NUMBER_IN_SPORT)
        && s_input.mode != SPORT
#endif
    ) {
        switch (s_input.explicitGear) {
            case M1: byte1 = 0x50; break;
            case M2: byte1 = 0x60; break;
            case M3: byte1 = 0x70; break;
            case M4: byte1 = 0x80; break;
            case M5: byte1 = 0x90; break;
            case M6: byte1 = 0xA0; break;
            case M7: byte1 = 0xB0; break;
            case M8: byte1 = 0xC0; break;
            default: byte1 = 0x00; break;
        }
    }

    // Byte 3 – Counter with high nibble cycling, low nibble fixed
    static uint8_t counter_high = 0;
    uint8_t byte3;

    if (s_input.currentGear == PARK || s_input.currentGear == REVERSE) {
        byte3 = (counter_high << 4) | 0x0C; // 0x0C to 0xFC
        counter_high = (counter_high + 1) % 16;
    } else {
 #if defined(GEAR_SPORT_TEXT)
        // "SPORT" follows the drive mode (sport and sport+). If the game does
        // not send a drive mode, it follows the sport gear mode.
        bool sport_text = s_input.drive_mode != DM_UNKNOWN
            ? (s_input.drive_mode == DM_SPORT || s_input.drive_mode == DM_SPORT_PLUS)
            : s_input.mode == SPORT;
        // 0x07 shows text "SPORT" on the cluster
        uint8_t sport = sport_text ? 0x07 : 0x0D;
 #else
        uint8_t sport = 0x0D;
 #endif

        byte3 = (counter_high << 4) | sport;
        counter_high = (counter_high + 1) % 15;
    }

    uint8_t byte4 = 0xF0; // "D"

    if (s_input.mode == SPORT) {
#if defined(GEAR_SPORT_S)
        byte4 = 0xF1; // "S"
#endif
    } else if (s_input.explicitGear != NONE && s_input.mode != AUTOMATIC) {
        byte4 = 0xF2; // "M" in manual mode
    }

    uint8_t byte2 = 0xFF;
    uint8_t byte5 = 0xFF;

#if defined(M_CLUSTER)
    // As a 2008 M3 sends it: byte 4 F8 shows "D" with the gear, F2 the plain gear, and byte 5
    // 5n the Drivelogic level n (1-5) next to it, here from the drive mode. D and sport show
    // "D1".."D7", manual the plain gear. The automatic's D (byte 1 0F) and S (F1) stay blank
    // on this cluster. P, R and N as above.
    byte2 = 0x9F;
    byte5 = 0x00;
    if (s_input.currentGear == DRIVE && s_input.explicitGear != NONE) {
        byte1 = (uint8_t)((s_input.explicitGear + 4) << 4);
        byte4 = s_input.mode == NORMAL ? 0xF2 : 0xF8;
        switch (s_input.drive_mode) {
            case DM_COMFORT:    byte5 = 0x51; break;
            case DM_SPORT:      byte5 = 0x53; break;
            case DM_SPORT_PLUS: byte5 = 0x55; break;
            default:            break;  // no Drivelogic shown
        }
    }
    // Unlike the normal cluster, it keeps showing the gear with the ignition off: lever "off"
    if (s_input.ignition < IG_ON) {
        byte0 = 0xF0;
        byte1 = 0x0F;
        byte4 = 0xF0;
    }
#endif

    uint8_t frame[8] = {
        byte0, byte1, byte2, byte3, byte4, byte5, 0xFF, 0xFF
    };

    canSend(ID, frame);
    return true;
}

#define DEFINE_CAN_SEND_SYMBOL(fn_name, signal_expr, symbol_const, interval, offset) \
    bool fn_name() {                                                                 \
        static bool last_value = false;                                              \
        static uint8_t counter = offset;                                             \
        bool value = (signal_expr) && (s_input.ignition >= IG_ON);                   \
        counter++;                                                                   \
        if (value != last_value || (counter % (interval) == 0)) {                    \
            last_value = value;                                                      \
            counter = 0;                                                             \
            canSendErrorLight(symbol_const, value);                                  \
            return true;                                                             \
        }                                                                            \
        return false;                                                                \
    }

bool shouldShowDoorOpenLeftWarning() {
    return s_input.currentGear != PARK && (
        s_input.doors.fl_open ||
        s_input.doors.rl_open
    );
}

bool shouldShowDoorOpenRightWarning() {
    return s_input.currentGear != PARK && (
        s_input.doors.fr_open ||
        s_input.doors.rr_open
    );
}

// Interval = 200 ms
DEFINE_CAN_SEND_SYMBOL(canSendEngineTempYellowSymbol, s_input.engine_temp_yellow && !s_input.engine_temp_red, OVERHEAT_YELLOW, 25, 0)
DEFINE_CAN_SEND_SYMBOL(canSendEngineTempRedSymbol, s_input.engine_temp_red, OVERHEAT_RED, 25, 1)
DEFINE_CAN_SEND_SYMBOL(canSendCheckEngineSymbol, s_input.check_engine, CHECK_ENGINE_DOUBLE, 25, 2)
DEFINE_CAN_SEND_SYMBOL(canSendClutchTempSymbol, s_input.clutch_temp, GEARBOX_TEMP_YELLOW, 25, 3)
DEFINE_CAN_SEND_SYMBOL(canSendOilWarningSymbol, s_input.oil_warn, OIL_RED, 25, 4)
DEFINE_CAN_SEND_SYMBOL(canSendBatteryWarningSymbol, s_input.battery_warn , BATTERY_RED, 25, 5)
DEFINE_CAN_SEND_SYMBOL(canSendBrakeTempSymbol, s_input.brake_temp, BRAKES_HOT, 25, 6)
DEFINE_CAN_SEND_SYMBOL(canSendTireDeflatedFl, s_input.tires.fl_deflated, LOW_TIRE_PRESSURE_FRONT_LEFT, 25, 7)
DEFINE_CAN_SEND_SYMBOL(canSendTireDeflatedFr, s_input.tires.fr_deflated, LOW_TIRE_PRESSURE_FRONT_RIGHT, 25, 8)
DEFINE_CAN_SEND_SYMBOL(canSendTireDeflatedRl, s_input.tires.rl_deflated, LOW_TIRE_PRESSURE_REAR_LEFT, 25, 9)
DEFINE_CAN_SEND_SYMBOL(canSendTireDeflatedRr, s_input.tires.rr_deflated, LOW_TIRE_PRESSURE_REAR_RIGHT, 25, 10)
DEFINE_CAN_SEND_SYMBOL(canSendTireDeflatedAll, s_input.tires.all_deflated, LOW_TIRE_PRESSURE_ALL, 25, 11)
DEFINE_CAN_SEND_SYMBOL(canSendRadiatorSymbol, s_input.radiator_warn, COOLANT_LOW, 25, 12)
DEFINE_CAN_SEND_SYMBOL(canSendDoorOpenLeft, shouldShowDoorOpenLeftWarning(), DOOR_OPEN_LEFT, 25, 13)
DEFINE_CAN_SEND_SYMBOL(canSendDoorOpenRight, shouldShowDoorOpenRightWarning(), DOOR_OPEN_RIGHT, 25, 14)
DEFINE_CAN_SEND_SYMBOL(canSendTailgateOpen, s_input.doors.tailgate_open, BOOT_OPEN, 25, 15)
DEFINE_CAN_SEND_SYMBOL(canSendEscDisabledSymbol, s_input.light_esc_disabled, DSC_TRIANGLE_DOUBLE, 25, 16)
DEFINE_CAN_SEND_SYMBOL(canSendBeaconSymbol, s_input.light_beacon, ALARM_LIGHT, 25, 17)
DEFINE_CAN_SEND_SYMBOL(canSendYellowTriangle, s_input.yellow_triangle, YELLOW_TRIANGLE, 25, 18)
DEFINE_CAN_SEND_SYMBOL(canSendRedTriangle, s_input.red_triangle, RED_TRIANGLE, 25, 19)
DEFINE_CAN_SEND_SYMBOL(canSendGearIssue, s_input.gear_issue, GEARBOX_ISSUE_YELLOW, 25, 20)
DEFINE_CAN_SEND_SYMBOL(canSendExclamationMark, s_input.exclamation_mark, EXCLAMATION_MARK_YELLOW, 25, 21)
DEFINE_CAN_SEND_SYMBOL(canSendAdblueLow, s_input.adblue_low, ADBLUE_REFILL_YELLOW, 25, 22)
DEFINE_CAN_SEND_SYMBOL(canSendCheckeredFlag, s_input.checkered_flag, CHECKERED_FLAG, 25, 23)
DEFINE_CAN_SEND_SYMBOL(canSendLimitYellow, s_input.limit_yellow, LIMIT_YELLOW, 25, 24)
DEFINE_CAN_SEND_SYMBOL(canSendLimitRed, s_input.limit_red, LIMIT_RED, 25, 25)

// Interval = 50 ms
DEFINE_CAN_SEND_SYMBOL(canSendTcSymbol, s_input.light_tc_active || s_input.light_tc_disabled, DTC_SYMBOL_ONLY, 100, 1)
DEFINE_CAN_SEND_SYMBOL(canSendEscSymbol, s_input.light_esc_active, DSC_TRIANGLE_SYMBOL_ONLY, 100, 2)

bool canSendCustomSymbol() {
    static bool last_state = false;
    static uint16_t last_number = 0;
    static uint8_t counter = 0;
    const bool changed = s_input.custom_light != last_number || last_state != s_input.custom_light_on;

    if (changed || (++counter % 10 == 0)) {
        last_state = s_input.custom_light_on;
        last_number = s_input.custom_light;
        counter = 0;
        canSendErrorLight(last_number, last_state);
        return true;
    }
    return false;
}

bool canSendOilLevel() {
    const uint32_t ID = 0x381;
    static uint8_t frame[8] = {0, 0, 0xFF, 0, 0, 0, 0, 0};

    // below min: 0x0C
    // min: 0x19
    // between min and middle: 0x26
    // middle: 0x35
    // between middle and max: 0x45
    // max: 0x55
    // above max: 0x5F
    frame[0] = s_input.oil_warn ? 0x0C : 0x35;
    // >MAX: e.g. 0xF1
    // OK: 0xF0
    // +1l: 0xF2
    frame[1] = s_input.oil_warn ? 0xF2 : 0xF0;

    canSend(ID, frame);
    return true;
}

inline uint8_t getCruiseTimer() {
    static uint8_t timer = 0;
    const uint8_t TIMER_STEP = 17;

    timer = (timer + TIMER_STEP) % 256;
    return timer;
}

#if !defined(CAN_CRUISE_ALT)
bool canSendCruiseControl() {
    const uint32_t ID = 0x193;

    static uint8_t last_kmh = 0xFE;
    static bool last_enabled = false;

    uint8_t kmh = s_input.cruise.enabled ? min(s_input.cruise.speed, (uint16_t)250) : 0xFE;
    uint8_t cruise_status = s_input.cruise.enabled ? 0xF4 : 0xF1; // 0xF5 for mph!
    uint8_t cc_flag = s_input.cruise.enabled ? 0x58 : 0x50;
    uint8_t speed_update = (kmh != last_kmh || s_input.cruise.enabled != last_enabled) ? 0x01 : 0x00;
    uint8_t byte3 = 0;
    uint8_t byte4 = 0;

    if (s_input.cruise.acc.distance) {
        cc_flag |= s_input.cruise.acc.distance + 1;
    }

    if (s_input.cruise.acc.yellow_car_static) {
        byte3 |= 0x10;
    }

    if (s_input.cruise.acc.foot_on_brake) {
        byte3 |= 0x20;
    }

    if (s_input.cruise.acc.red_car_blinking) {
        byte4 |= 0x01;
    }

    last_kmh = kmh;
    last_enabled = s_input.cruise.enabled;

    uint8_t frame[8] = {
        getCruiseTimer(),
        kmh,
        cruise_status,
        byte3,
        byte4,
        cc_flag,
        speed_update,
        0x00
    };

    canSend(ID, frame);
    return true;
}
#else
bool canSendCruiseControl() {
    const uint32_t ID = 0x200;
    uint8_t frame[8] = {0};
    canSend(ID, frame);
    return true;
}
#endif

// CAN read
void handle1B4(const uint8_t* data) {
    int16_t rawHigh = (int16_t)data[1] - 192;
    uint16_t rawLow = data[0];
    uint16_t rawSpeed = ((uint16_t)rawHigh * 256 + rawLow);
    uint16_t mph = rawSpeed / 16;

    // Integer-based km/h conversion with rounding
    uint16_t kmh = (uint32_t)(mph * 160934 + 50000) / 100000;

    const char* handbrake = (data[5] & 0x02) ? "ON" : "OFF";

    serial_printf(pc, "[CAN1B4] Speed: %u km/h, Handbrake: %s\n", kmh, handbrake);
}

void handle330(const uint8_t* data) {
    s_refueling.avgFuelFromCluster = data[3];
    uint8_t left = data[4];
    uint8_t right = data[5];
    uint16_t rawRange = (data[7] << 8) | data[6];
    uint16_t range = rawRange / 16;

    serial_printf(pc, "[CAN330] AvgFuel: %u L, L: %u, R: %u, Range: %u km\n",
        s_refueling.avgFuelFromCluster, left, right, range);
}

void handle2C0(const uint8_t* data) {
    serial_printf(pc, "[CAN2C0] Brightness %X %X %X %X\n",
        data[0], data[1], data[2], data[3]);
}

void handle2CA(const uint8_t* data) {
    float temp_c = (data[0] / 2.0f) - 40.0f;
    serial_printf(pc, "[CAN2CA] Outside Temp: %.1f°C\n", temp_c);
}

void handle2F8(const uint8_t* data) {
    uint8_t hour = data[0];
    uint8_t minute = data[1];
    uint8_t second = data[2];
    uint8_t day = data[3];
    uint8_t month = data[4] >> 4;
    uint16_t year = data[5] | (data[6] << 8);

    serial_printf(pc, "[CAN2F8] Time: %02u:%02u:%02u Date: %02u.%02u.%u\n",
        hour, minute, second, day, month, year);
}

static const CanHandlerEntry handler_table[] = {
#ifdef READ_FRAMES_FROM_CLUSTER_1B4
    { 0x1B4, handle1B4 },
#endif
    { 0x330, handle330 },
#ifdef READ_FRAMES_FROM_CLUSTER_2C0
    { 0x2C0, handle2C0 },
#endif
#ifdef READ_FRAMES_FROM_CLUSTER_2CA
    { 0x2CA, handle2CA },
#endif
#ifdef READ_FRAMES_FROM_CLUSTER_2F8
    { 0x2F8, handle2F8 },
#endif
};

static const size_t handler_count = sizeof(handler_table) / sizeof(handler_table[0]);

// CAN write queue
const int MaxQueueSize = 64;
bool (*canQueue[MaxQueueSize])();
int queueHead = 0;
int queueTail = 0;

bool queueIsEmpty() { return queueHead == queueTail; }
bool queueIsFull() { return ((queueTail + 1) % MaxQueueSize) == queueHead; }
void queuePush(bool (*f)()) { if (!queueIsFull()) { canQueue[queueTail] = f; queueTail = (queueTail + 1) % MaxQueueSize; } }
bool (*queuePop())() { if (!queueIsEmpty()) { bool (*f)() = canQueue[queueHead]; queueHead = (queueHead + 1) % MaxQueueSize; return f; } return nullptr; }

void setup() {
#ifdef LED_BUILTIN
    pinMode(LED_BUILTIN, OUTPUT);
#endif
    pinMode(REFUELING_LED_PIN, OUTPUT);

    serialBegin();

    canBegin();

#if defined(USE_AD5272_AMBIENT)
    if (!ambientTemp.begin()) {
        pc.println("AD5272 ambient temp sensor init failed");
    } else {
        pc.println("AD5272 initialized successfully");
        ambientTemp.setTemperature((float)s_input.ambient_temp / 10.f);
    }
#endif
}

void checkRefuelingStatus() {
    static uint8_t avgFuelLast = s_refueling.avgFuelFromCluster;

    if (avgFuelLast == s_refueling.avgFuelFromCluster) {
        if (s_refueling.counter) {
            s_refueling.counter--;
        }
    } else {
        s_refueling.counter = s_refueling.counterCycles;
    }

    if (!s_refueling.counter) {
        digitalWrite(REFUELING_LED_PIN, LOW);
    }

    avgFuelLast = s_refueling.avgFuelFromCluster;
}

#if defined(USE_AD5272_AMBIENT)
void updateAmbientTemperature() {
    static float current_temp = (float)s_input.ambient_temp / 10.f;
    float target_temp = (float)s_input.ambient_temp / 10.f;

    // Move towards target at max 0.1°C per second
    const float max_change = 0.1f;
    float delta = target_temp - current_temp;

    if (delta > max_change) {
        current_temp += max_change;
    } else if (delta < -max_change) {
        current_temp -= max_change;
    } else {
        current_temp = target_temp;
    }

    ambientTemp.setTemperature(current_temp);
}
#endif

void loop() {
    uint32_t now_us = micros();
    uint32_t now_ms = now_us / 1000;

    // Main loop is executed every 10 ms
    if (now_ms - s_timers.lastTime >= 10) {
        s_timers.lastTime = now_ms;

        // Send every 100 ms
        if (s_timers.canCounter % 10 == 0) {
            queuePush(canSendIgnitionFrame);
            queuePush(canSendEngineTempAndFuelInjection);
            queuePush(canSendDmeStatus);
            queuePush(canSendVehicleDynamics);
            queuePush(canSendSpeed);
            queuePush(canSendRPM);
            queuePush(canSendShiftIndicator);
        }
        // Send every 50 ms
        if (s_timers.canCounter % 5 == 1) {
            queuePush(canSendTcSymbol);
            queuePush(canSendEscSymbol);
            queuePush(canSendHandbrake);
            queuePush(canSendLights);
        }
        // Send every 200 ms (group 1)
        if (s_timers.canCounter % 20 == 7) {
            queuePush(canSendCruiseControl);
            queuePush(canSendIndicator);
            queuePush(canSendAbs);
            queuePush(canSendAbsCounter);
            queuePush(canSendAirbagCounter);
            queuePush(canSendFuel);
            queuePush(canSendGearboxData);
            queuePush(canSendSteeringWheel);
        }
        // Send every 200 ms (symbols)
        if (s_timers.canCounter % 20 == 13) {
            queuePush(canSendEngineTempYellowSymbol);
            queuePush(canSendEngineTempRedSymbol);
            queuePush(canSendCheckEngineSymbol);
            queuePush(canSendClutchTempSymbol);
            queuePush(canSendOilWarningSymbol);
            queuePush(canSendBatteryWarningSymbol);
            queuePush(canSendCustomSymbol);
            queuePush(canSendBrakeTempSymbol);
            queuePush(canSendTireDeflatedFl);
            queuePush(canSendTireDeflatedFr);
            queuePush(canSendTireDeflatedRl);
            queuePush(canSendTireDeflatedRr);
            queuePush(canSendTireDeflatedAll);
            queuePush(canSendRadiatorSymbol);
            queuePush(canSendDoorOpenLeft);
            queuePush(canSendDoorOpenRight);
            queuePush(canSendTailgateOpen);
            queuePush(canSendEscDisabledSymbol);
            queuePush(canSendBeaconSymbol);
            queuePush(canSendYellowTriangle);
            queuePush(canSendRedTriangle);
            queuePush(canSendGearIssue);
            queuePush(canSendExclamationMark);
            queuePush(canSendAdblueLow);
            queuePush(canSendCheckeredFlag);
            queuePush(canSendLimitYellow);
            queuePush(canSendLimitRed);
        }
        // Send every 500 ms
        if (s_timers.canCounter % 50 == 5) {
            queuePush(canSuppressService);
        }
        // Send every 1 s
        if (s_timers.canCounter % 100 == 35) {
            queuePush(canSendTime);
            checkRefuelingStatus();
#if defined(USE_AD5272_AMBIENT)
            updateAmbientTemperature();
#endif
        }
        // Send every 5 s
        if (s_timers.canCounter % 500 == 45) {
            queuePush(canSuppressSos);
        }
        // Send every 10 s
        if (s_timers.canCounter % 1000 == 47) {
            queuePush(canSendOilLevel);
        }

        s_timers.canCounter++;
    }

    // Allow 3 ms time for the serial CAN bus to transmit the frame. With 115200 baud
    // rate to Serial CAN bus and 100 kbs CAN bus this should be enough but 1-2 ms isn't
    if (now_us - s_timers.lastTaskTime >= 3000) {
        bool (*task)() = queuePop();
        if (task && task()) {
            // Many of the functions do not send a CAN frame every time they are called (e.g. the ones that only update when the value changes)
            // so only update the task time if a frame was actually sent to avoid blocking the sending with NOOP tasks in the queue
            s_timers.lastTaskTime = now_us;
        }
    }

    serialPoll();

    canPoll(handler_table, handler_count);
}
