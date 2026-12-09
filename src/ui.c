// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui.c
 * @brief UI action functions + ui_process dispatcher
 *
 * Ported from Proteus IID (AVR) to Proteus32 (CH32V003).
 * Low-level brightness/DAC functions are kept from the original Proteus32 ui.c.
 *
 * AUX LED calls and EEPROM writes are intentionally left as comments,
 * replaced by EE_PRINTF debug output, per integration requirements.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "ui.h"
#include "ui_table.h"
#include "array.h"
#include "aux_leds.h"
#include "ob.h"
#include "adc.h"
#include "app_data.h"
#include "dac.h"
#include "timers.h"
#include "limiters.h"
#include "main.h"
#include "led_gpio.h"

#ifndef MIN
#define MIN(a, b)   (((a) < (b)) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b)   (((a) > (b)) ? (a) : (b))
#endif

/*******************************************************************************
 *  Global state
 ******************************************************************************/

uint8_t mode_default = DEFAULT_MODE;
/* CMODE_TURBO: каскад защиты по напряжению стартует без ограничений (см. ui_init). */
uint8_t mode_current = CMODE_TURBO;

DRIVER_Mode_t driver_mode = MODE_OFF;
bool stop_bit = false;

uint16_t step_tc;
uint16_t step_user;
uint16_t max_step = MAX_STEP;
uint16_t step_default = DEFAULT_STEP;

RUMP_Dir_t direction = DIR_UP;

PSTEP_t ps;

uint8_t clicks_count = 0;
uint8_t ui_table_idx = 1;        // runtime selector for dispatch tables
uint8_t ui_save = 0;
bool menu_beacon_mute = false;   // session-only AUX beacon mute while in menu
uint8_t strobe_index = 0;

static uint8_t bt_r_time = 0;    // direction timeout counter
static bool ui1_was_pressed;
static bool ui_select_from_slot;
static bool hold_guard;          // suppress HOLD repeats until the button is released
static uint16_t step_tactic;     // яркость моментарки: турбо-память (как в Proteus-IID)
static uint8_t ui_cfg_idx = 0xFF; // last ui_table_idx the button timing was applied for
#if USE_BLOCK
static DRIVER_Mode_t saved_block_mode = MODE_BLOCK;
#endif
static uint16_t lock_light_ticks = 0;

/*******************************************************************************
 *  UI2 discrete brightness table -- scaled to Proteus32 9-bit range (0..511)
 ******************************************************************************/

static const uint16_t modes[MODES_QTY] = {0, 20, 74, 136, 220, 360, 511};

/**
 * @brief Check whether the main LED driver is physically active.
 * @return true in normal ON mode and in the button-locked ON mode.
 */
bool driver_is_active(void)
{
    return driver_mode == MODE_ON || driver_mode == MODE_BLOCK_ON || driver_mode == MODE_BLOCK_LIGHT;
}

/*******************************************************************************
 *  Power / DAC helpers (Proteus32)
 ******************************************************************************/

/** @brief Power-on sequence: reset limiters, enable DAC, init I2C. */
void ON_POWER(void)
{
    //EE_PRINTF("[UI] ON PWR.\r\n");
    reset_limiters();
    dac_pwrpin_on();
    wait_ms(10);  // DAC power-on reset / wake-up
    i2c_init(400000);
}

/** @brief Power-off sequence: deinit I2C, disable DAC. */
void OFF_POWER(void)
{
    //EE_PRINTF("[UI] OFF PWR.\r\n");
    i2c_deinit();
    dac_pwrpin_off();
}

/** @brief Set EEPROM defaults for all application parameters. */
void ee_defaults(void)
{
    EE.uif = 0;
    UIF_SET_UI_INDEX(EE.uif, 1);
    UIF_SET_OFF_BCKL(EE.uif, 1);
    UIF_SET_UI2(EE.uif, DEFAULT_MODE);

    EE.aux = 0;
    AUXF_SET_BCKLIGHT_COLOR(EE.aux, BCK_COLOR_RED);
    AUXF_SET_BCKLIGHT_TYPE(EE.aux, BCK_TYPE_ON);
    AUXF_SET_BEACON_MODE(EE.aux, BCON_1S);
    AUXF_SET_BEACON_ON(EE.aux, 1);
#if USE_IND_RGB
    AUXF_SET_BEACON_TYPE(EE.aux, BT_GRN);   /* RGB: индекс 0..3, не маска */
#else
    AUXF_SET_BEACON_TYPE(EE.aux, GRN_LED);
#endif

    EE.usr = 0;
    USRF_SET_LOCK_MIN_EN(EE.usr, 1);
    USRF_SET_TCALIBR(EE.usr, TCALIBR_DEFAULT);

    CFG_SET_UI1(EE, DEFAULT_STEP);

    EE.slots_packed[0] = (uint8_t)((SLOT_DEFAULT_2CH << 4) | (SLOT_DEFAULT_1CH & 0x0Fu));
    EE.slots_packed[1] = (uint8_t)((SLOT_DEFAULT_3CH << 4) | (SLOT_DEFAULT_3C & 0x0Fu));
    EE.slots_packed[2] = (uint8_t)((SLOT_DEFAULT_4CH << 4) | (SLOT_DEFAULT_4C & 0x0Fu));
    EE.slots_packed[3] = (uint8_t)((SLOT_DEFAULT_5CH << 4) | (SLOT_DEFAULT_5C & 0x0Fu));
    EE.slots_packed[4] = (uint8_t)((SLOT_DEFAULT_6CH << 4) | (SLOT_DEFAULT_6C & 0x0Fu));
}

/**
 * @brief Check whether a ui_table_idx selects a discrete (UI2/UI3) interface.
 * @param idx ui_table_idx value (1..3 for interfaces, 5/6 for menus).
 * @return true for the discrete brightness interfaces UI2 (2) and UI3 (3).
 */
#define UI_IS_DISCRETE(idx) ((idx) == 2U || (idx) == 3U)

/**
 * @brief Clamp brightness target to thermal ceiling.
 * @param step Requested brightness step.
 * @return min(step, MAX_STEP - limiter) when step > 0, or 0 when off/fault.
 */
uint16_t get_step_tc(uint16_t step)
{
    if (thermal_fault_active() || !step)
        return 0u;

    if (UI_IS_DISCRETE(ui_table_idx) && (step <= modes[CMODE_MID]))
        return step;

    uint16_t tc_step = (MAX_STEP > limiter) ? (uint16_t)(MAX_STEP - limiter) : 1u;
    return (step <= tc_step) ? step : tc_step;
}

/**
 * @brief Get minimum brightness floor.
 * @param step If non-zero, returns moon level offset; otherwise 0.
 * @return ml + BASE_MOON_LEVEL or 0.
 */
static inline uint16_t get_min_level(uint16_t step)
{
    return step ? (uint16_t)(OB_CFG->ml + BASE_MOON_LEVEL) : 0u;
}

/**
 * @brief Convert 9-bit brightness step to 12-bit DAC value with gamma correction.
 * @param val 9-bit step (0-511).
 * @return 12-bit DAC value (0-4095).
 */
uint16_t getBright_CRT_9to12Bit(uint16_t val)
{
    if (val < 2) return val;
    if (val < 32) return 1;
    if (val >= MAX_STEP) return DAC_MAX_VALUE;

    uint32_t x = val;
    return (uint16_t)((x * x * x) >> 15);
}

/** @brief Set DAC output to gamma-corrected + moon level value for given step. */
void out_set_stc(uint16_t step)
{
    uint16_t out = getBright_CRT_9to12Bit(step) + get_min_level(step);
    if (out > DAC_MAX_VALUE) out = DAC_MAX_VALUE;
    dac_set_voltage(out);
}

/**
 * @brief Turn on driver (power, direction, vwarning).
 * @return 1 if power was applied, 0 if already on or blocked.
 *
 * При включении гасит слабую подсветку кнопки (при выключенном exaux):
 * aux_refresh_backlight() пересчитывает её по новому driver_mode.
 */
uint8_t on_driver(void)
{
    /* Обычное включение в не-тактическом UI возвращает моментарку на
     * сохранённый уровень; в тактическом UI (ui_table_idx == 0) сброса нет —
     * уровень, набранный турбо-сессией, держится до перезагрузки. */
    if (ui_table_idx)
        step_tactic = 0;

    if (driver_mode < MODE_BLOCK_C)
    {
        return 0;
    }

    if (driver_mode < MODE_ON)
    {
        EE_PRINTF("[UI] ON DRV.\r\n");
        if (aux_needs_dac())
            off_aux_cmd(false);
        ON_POWER();
        vwarning = VWARNING_NONE;
        direction = DIR_UP;
        driver_mode = MODE_ON;
        aux_refresh_backlight();
        return 1;
    }

    return 0;
}

/**
 * @brief Turn off driver with optional soft-start ramp-down.
 * @param reset_step If true, clear step_tc.
 * @param ss_speed   Soft-start speed for ramp-down.
 *
 * Возвращает слабую подсветку кнопки (при выключенном exaux):
 * aux_refresh_backlight() пересчитывает её по driver_mode = MODE_OFF.
 */
void off_driver(uint8_t reset_step, SoftStartSpeed_t ss_speed)
{
    EE_PRINTF("[UI] OFF DRV.\r\n");

    driver_mode = MODE_OFF;
    direction = DIR_UP;

    /* Свежий каскад защиты по напряжению на следующее включение:
     * scan_voltage() стартует с потолка get_stepi(CMODE_TURBO) = MAX_STEP. */
    mode_current = CMODE_TURBO;
    reset_voltage_latches();
    max_step = MAX_STEP;

    set_current(0, ss_speed);
    if ((ss_speed != SS_NO) && !step_tc)
        OFF_POWER();

    reset_limiters();

    if (ps.use_prev)
    {
        step_tc = 0;
        ps.use_prev = false;
        if (!ps.start)
        {
            if (ui_table_idx == 1)
                step_default = ps.pr_step;
            else
                mode_default = ps.pr_step;
        }

        /* Турбо-сессия завершилась выключением: следующая моментарка должна
         * ударить на максимум.  В step_default уровень турбо намеренно не
         * пишется (память хранит до-сессионный уровень), поэтому «max»
         * переносится отдельной переменной. */
        step_tactic = MAX_STEP;
    }

    stop_aux_if(IDM_VWARNING, false);
    stop_aux_if(IDM_BEACON, false);
    aux_refresh_backlight();    /* свет погас — вернуть слабую подсветку (exaux off) */

    /* Memory mode: сессионная яркость/режим (step_default/mode_default)
     * хранится только в SRAM — Standby сохраняет её во время сна, во
     * flash ничего не пишется. EE.ui1/EE.uif — базовые уровни по умолчанию
     * (Power-On Defaults): их меняют лишь явные действия (5 кликов,
     * меню, слоты, сброс). К этому моменту значения уже очищены от
     * турбо-сессии (ps.start), так что следующее включение стартует
     * с последнего уровня текущей сессии. */

    off_auto_repeat();

    if (reset_step)
        step_tc = 0;
}

/**
 * @brief Low-level brightness set (bypasses step_user).
 * @param step_target Target step value.
 * @param ss_speed    Soft-start speed (SS_NO for instant).
 */
void set_current_ll(uint16_t step_target, SoftStartSpeed_t ss_speed)
{
    /* Запоминание последней яркости при выключении (аналог set_current_ll
     * Proteus-IID, button.c:89). В турбо-сессии, запущенной двойным кликом
     * из OFF (ps.use_prev && ps.start), уровень турбо в память не попадает:
     * как в AVR, off_driver() восстанавливает pr_step только при !ps.start,
     * поэтому здесь захват step_tc == уровня турбо подавлен. */
    if (!step_target && step_tc && !step_user && !(ps.use_prev && ps.start))
        step_default = step_tc;

    if (ss_speed != SS_NO)
        ss_init(step_target, step_tc, ss_speed);
    else
    {
        ss_cancel();
        out_set_stc(step_target);
        step_tc = step_target;
    }
}

/**
 * @brief Set brightness with power management.
 * @param step_target Target step value.
 * @param ss_speed    Soft-start speed.
 */
void set_current(uint16_t step_target, SoftStartSpeed_t ss_speed)
{
    step_user = step_target;
    set_current_ll(get_step_tc(step_target), ss_speed);
    if ((!step_target) && (!ss_speed)) OFF_POWER();
}

/** @brief Cancel auto-repeat (stop_bit) if button is held. */
void off_auto_repeat(void)
{
    if (Pressed)
        stop_bit = true;
}

/**
 * @brief Increment brightness by one step (UI1 ramping).
 *
 * SS_SLOW (паритет с Proteus-IID): переход ±1 завершается за один тик
 * 160 Гц, а активный спад (лимитер/потолок) не обрывается мгновенно, а
 * ретаргетится с текущей позиции ss_init() — ступенчатых скачков нет.
 *
 * Упор рампинга в потолок по напряжению (каскад урезал mode_current)
 * сигнализируется ERRO_RED. Термолимитер здесь не сигнализируется:
 * индикация привязана только к напряжению.
 */
void step_up_ui1(void)
{
    if (step_user < max_step)
        set_current(step_user + 1u, SS_SLOW);
    else if ((mode_current < CMODE_TURBO) && !aux_is_active())
        aux_err_now();
}

/**
 * @brief Decrement brightness by one step (UI1 ramping).
 *
 * SS_SLOW — см. step_up_ui1(): плавный ретаргет вместо мгновенного сброса.
 */
void step_down_ui1(void)
{
    if (step_user > 1u)
        set_current(step_user - 1u, SS_SLOW);
}

/** @brief Ramp up/down one step from hold (UI1). */
void on_rumpup_ui1(void)
{
    on_driver();
    ps.use_prev = false;
    if (direction)
        step_up_ui1();
    else
        step_down_ui1();
}

/** @brief Ramp down one step from hold (UI1). */
void on_rumpdown_ui1(void)
{
    ps.use_prev = false;
    step_down_ui1();
}

/** @brief Go to memorised/default brightness (UI1 click). */
void on_xmode_ui1(void)
{
    ps.use_prev = false;
    on_driver();
    set_current(UIF_GET_USE_MEMORY(EE.uif) ? (step_user ? step_user : step_default) : CFG_GET_UI1(EE), SS_FAST);
}

/** @brief Toggle turbo mode (max brightness) with prev-step recall (UI1). */
void on_turbo_ui1(void)
{
    if (!ps.use_prev)
    {
        ps.start = on_driver();
        ps.pr_step = step_user ? step_user : step_default;
        ps.use_prev = true;
        /* Турбо = максимум: если каскад защиты по напряжению уже урезал
         * потолок ниже CMODE_TURBO, запрошенная яркость недостижима —
         * сигнализируем ERRO_RED независимо от предыдущего состояния
         * драйвера (фикс «индикация работает через раз»). */
        if (mode_current < CMODE_TURBO)
            aux_err_now();
        set_current(get_stepi(mode_current), SS_FAST);
    }
    else
    {
        ps.use_prev = false;
        if (ps.start)
            off_driver(true, SS_FAST);
        else
        {
            direction = DIR_UP;
            set_current(ps.pr_step, SS_FAST);
        }
        step_default = ps.pr_step;
    }
}

/** @brief Force off (no ramp-down, used for mode switch). */
void off_driver_false(void)
{
//    EE_PRINTF("[UI] OFF DRV false\r\n");
    driver_mode = MODE_OFF;
    /* Память режимов (аналог off_driver_false Proteus-IID, button.c:499).
     * Турбо-сессия, запущенная двойным кликом из OFF (ps.use_prev &&
     * ps.start), в память не пишется: mode_current == CMODE_TURBO должен
     * быть отброшен — так же поступает гвард if(!ps.start) в off_driver()
     * AVR. Условие (ui_table_idx == 2 || == 3) не даёт выключению из UI1
     * (там mode_current — состояние каскада защиты по напряжению, а не
     * выбранный режим) затирать память UI2. Турбо из ON (ps.start == 0)
     * не трогаем: его откатывает блок if(!ps.start) в off_driver(). */
    if (UI_IS_DISCRETE(ui_table_idx) &&
        (mode_current != CMODE_OFF) && !(ps.use_prev && ps.start))
        mode_default = mode_current;
    mode_current = CMODE_OFF;
    off_driver(false, SS_FAST);
}

/*******************************************************************************
 *  AUX indicator helper 
 ******************************************************************************/

/**
 * @brief Set AUX indicator LED to green or red (single flash).
 * @param ind_clr IND_GRN for green, IND_RED for red.
 */
static __attribute__((noinline)) void clr_indicator(ind_clr_t ind_clr)  // бывшая onoff_indicator
{
    off_auto_repeat();
    if (ind_clr == IND_GRN)
        aux_on();   // green
    else
        aux_off();  // red
}

/**
 * @brief Подтверждение «прерыванием света»: гашение 30 мс и восстановление
 *        запрошенного уровня (индикация как при сохранении яркости).
 *
 * DAC остаётся запитан (out_set_stc, а не set_current): свет именно мигает,
 * а не перезапускается; step_user/soft-start/лимитер не затрагиваются.
 * Вызывать только при горящем драйвере.
 *
 * noinline: три точки вызова (save_def_blink, slot_block, unblock_drv) —
 * одиночная копия с jal дешевле встроенных копий (как clr_indicator).
 */
static __attribute__((noinline)) void blink_light(void)
{
    out_set_stc(0);
    wait_ms(30);
    out_set_stc(get_step_tc(step_user));
}

/**
 * @brief Подтверждение блокировки/разблокировки.
 * @param light_on Свет горел до переключения режима.
 * @param unlock   true — разблокировка (aux_on), false — блокировка (aux_off).
 *
 * При выключенном exaux и горящем свете подтверждение даётся прерыванием
 * света (blink_light(), как при сохранении яркости); иначе — прежней AUX-
 * вспышкой (красная при блокировке, зелёная при разблокировке).
 */
static __attribute__((noinline)) void block_ack(bool light_on, bool unlock)
{
    if (light_on && !(EE.uif & UIF_EAUX_ONOFF_MASK))
        blink_light();
    else if (unlock)
        aux_on();
    else
        aux_off();
}

/*******************************************************************************
 *  Slot action functions
 ******************************************************************************/

/**
 * @brief Shared body of the five "flip an EE flag bit and show it" slots.
 *
 * The toggling slots (backlight type, beacon on, memory recall, ext-aux warn,
 * IPS mode) differ only in which byte and which bit they flip, so the flip,
 * the read-back and the indication live here once.  All five flags passed
 * below are one bit wide (each *_MASK is 0x01u << *_SHIFT).  app_data.h also
 * holds wider fields (UIF_UI_INDEX_MASK, UIF_UI2_MASK, USRF_TCALIBR_MASK,
 * AUXF_BCKLIGHT_COLOR_MASK, AUXF_BEACON_MODE_MASK, USRF_LOCK_MIN_TIME_MASK) —
 * this helper must NOT be used for those: it only ever touches bit 0.
 * @param field EE byte to flip in place.
 * @param shift Bit position of the flag inside that byte.
 */
static __attribute__((noinline)) void slot_toggle_ack(volatile uint8_t *field,
                                                       uint8_t shift)
{
    uint8_t val = (uint8_t)(*field ^ (uint8_t)(1u << shift));
    *field = val;
    clr_indicator((ind_clr_t)((val >> shift) & 1u));
}

/** @brief Enter tactical momentary mode (slot). */
void slot_tactical(void)
{
    ui_table_idx = 0;
    clr_indicator(IND_GRN);
}

/** @brief Toggle backlight type (slot). */
void slot_backlight(void)
{
    slot_toggle_ack(&EE.aux, AUXF_BCKLIGHT_TYPE_SHIFT);
    aux_refresh_backlight();
}

/** @brief Toggle beacon on/off (slot). */
void slot_beacon(void)
{
    slot_toggle_ack(&EE.aux, AUXF_BEACON_ON_SHIFT);
}

/** @brief Toggle memory recall (slot). */
void slot_memory(void)
{
    slot_toggle_ack(&EE.uif, UIF_USE_MEMORY_SHIFT);
}

/** @brief Empty slot — no operation. */
void slot_empty(void) {}

/* USE_STROBE / USE_BLOCK: функции объявлены всегда (main_op[] ссылается на них
 * безусловно), гейтинг — только на уровне тела, как slot_batt_ind()/calibration().
 * Иначе выключение флага в config.h ломает линковку. */

/** @brief Enter strobe mode (slot). */
void slot_strobe(void)
{
#if USE_STROBE
    uint8_t start = on_driver();
    driver_mode = MODE_STROB;
    ps.use_prev = true;
    ps.pr_step = step_default;
    ps.start = start;

    ss_cancel();
    start_aux_strobe(strobe_index);
 #endif
}

/** @brief Cycle to next strobe pattern. */
void up_strobe(void)
{
#if USE_STROBE
    off_auto_repeat();
    stop_aux_if(IDM_STROBE, false);
    if (++strobe_index == STROBE_COUNT) strobe_index = 0;
    start_aux_strobe(strobe_index);
#endif
}

/** @brief Turn off strobe and driver. */
void off_strobe(void)
{
#if USE_STROBE
    stop_aux_if(IDM_STROBE, false);
    /* step_default/mode_default и ps.use_prev уже восстановлены внутри
     * off_driver() (ветка if (ps.use_prev)) — повторных действий не нужно. */
    off_driver(false, SS_NO);
#endif
}

/** @brief Enter block (locator beacon) mode.
 *
 * Индикация: при горящем свете (MODE_ON → MODE_BLOCK_ON) и выключенном
 * exaux подтверждение даётся прерыванием света (blink_light(), как при
 * сохранении яркости); иначе — прежняя красная вспышка aux_off().
 */
void slot_block(void)
{
#if USE_BLOCK
    /* Чистая блокировка: маяк следует глобальной настройке,
     * вооружение из «Блокировка + маяк» снимается (инвариант:
     * beacon_lock_armed ⟺ тёмная блокировка пришла из slot_block_beacon). */
    bool was_on = (driver_mode == MODE_ON);
    beacon_lock_armed = false;
    driver_mode = was_on ? MODE_BLOCK_ON : MODE_BLOCK;
    block_ack(was_on, false);
#endif
}

/** @brief Enter block + beacon combo mode.
 *
 * Тёмная блокировка (MODE_BLOCK0) с вооружённым на время блокировки поисковым
 * маяком: beacon_lock_armed обходит выключенную настройку AUXF_BEACON_ON, но не
 * пишет в EE (флаг сессионный). Период/цвет маяка — из EE.aux как есть.
 * start_aux_beacon() здесь не вызывается: красная вспышка подтверждения
 * (aux_off) занимает AUX-канал — маяк стартует на первом OFF-сне (main.c).
 */
void slot_block_beacon(void)
{
#if USE_BLOCK
    driver_mode = MODE_BLOCK0;
    beacon_lock_armed = true;
    aux_off();
#endif
}

/** @brief Exit block mode, return to normal.
 *
 * Индикация симметрична slot_block(): если до разблокировки свет горел
 * (MODE_BLOCK_ON) и exaux выключен — прерывание света (blink_light());
 * иначе — прежняя зелёная вспышка aux_on(). MODE_BLOCK_LIGHT (мини-свет)
 * сохраняет уровень света, а UI1 снова использует потолок защиты.
 */
void unblock_drv(void)
{
#if USE_BLOCK
    lock_light_ticks = 0;
    /* Единственный выход из блокировки: вооружённый маяк снимается,
     * на ближайшем OFF-сне маяк вернётся к глобальной настройке. */
    beacon_lock_armed = false;
    bool was_on = (driver_mode == MODE_BLOCK_ON);
    if (driver_mode == MODE_BLOCK_LIGHT && ui_table_idx == 1u)
    {
        /* В мини-свете CMODE_MIN задаёт режим отсечки разряда.
         * В UI1 рабочий потолок берём из отдельной защёлки напряжения. */
        mode_current = volt_stop_mode;
        max_step = get_ui1_ramp_ceiling(get_stepi(mode_current));
        /* При разблокировке удержанием предстоящее отпускание сменит направление. */
        direction = ui1_was_pressed ? DIR_DOWN : DIR_UP;
    }
    if (driver_mode == MODE_BLOCK_ON || driver_mode == MODE_BLOCK_LIGHT)
        driver_mode = MODE_ON;
    else
        driver_mode = MODE_OFF;
    block_ack(was_on, true);
#endif
}

/** @brief Turn on temporary CMODE_MIN light in lockout mode.
 *
 * Свет включается в обход on_driver(), поэтому гашение слабой подсветки
 * (при выключенном exaux) делается здесь отдельным aux_refresh_backlight().
 */
void lock_light_on(DRIVER_Mode_t prev_mode)
{
#if USE_BLOCK
    saved_block_mode = prev_mode;
    driver_mode = MODE_BLOCK_LIGHT;
    ps.use_prev = false;
    if (aux_needs_dac())
        off_aux_cmd(false);
    ON_POWER();
    vwarning = VWARNING_NONE;
    direction = DIR_UP;
    mode_current = CMODE_MIN;
    set_curri(CMODE_MIN);
    aux_refresh_backlight();    /* мини-свет горит — погасить слабую подсветку */
    lock_light_ticks = (uint16_t)(((uint16_t)(USRF_GET_LOCK_MIN_TIME(EE.usr) & 0x03u) + 1u) * 2400u);
#endif
}

/** @brief Turn off temporary lockout light and restore locked mode. */
void lock_light_off(void)
{
#if USE_BLOCK
    lock_light_ticks = 0;
    off_driver(false, SS_FAST);
    driver_mode = saved_block_mode;
#endif
}


/*******************************************************************************
 *  Reset / calibration
 ******************************************************************************/

/** @brief Reset all settings to EEPROM defaults (engineering menu). */
void reset2def(void)
{
    ee_defaults();
    ob_ResetToDefaults();   /* also reset OB calibration (tc/vc) */
    ui_save = UIF_GET_UI_INDEX(EE.uif);
    ui_table_idx = ENG_MENU_IND;
    clr_indicator(IND_GRN);
}

/** @brief Число свежих пар АЦП в калибровочной серии (усреднение шума NTC). */
#define CALIB_SAMPLE_PAIRS     32u

/** @brief Пауза между парами серии, мс (декорреляция выборок). */
#define CALIB_SAMPLE_PAUSE_MS  2u

/** @brief Measure Vbat (в кодах Vrefint) and temperature, save vc/tc to Option Bytes.
 * vc/tc допускаются только в окне ±0.29 В (VC_CLIP_MAX/MIN) и ±5 °C
 * (TC_CLIP_MAX/MIN, ~±44 кода); вне окна калибровка отвергается целиком
 * и прежние значения OB сохраняются.
 *
 * В меню (MODE_OFF) главный цикл АЦП не опрашивает (гейт driver_is_active
 * в тике 30 Гц), поэтому калибровка обязана взять собственную серию свежих
 * пар — иначе она сравнит стенд 4.2 В с кодом на момент подачи питания.
 * Дельты считаются от усреднённых СЫРЫХ кодов (vrefint_raw_adc,
 * raw_temperature_adc): EMA после скачка стенда 4.9→4.2 В несёт остаточное
 * смещение даже после 32 пар, а усреднение NTC обязательно — он шумит сильнее
 * внутреннего датчика. Невалидная пара серии отклоняет калибровку целиком
 * (красная индикация), прежние значения vc/tc не трогаются. */
void calibration(void)
{
#if USE_MENU
    /* Блокирующая серия: только по клику из меню, вне действия таймерных
     * задач главного цикла (без WDT). 32 пары × (преобразование + 2 мс)
     * ≈ 96 мс — меньше уже существующих блокировок меню (menu_entry_flash
     * 500 мс, menu_wait_release 2 с). */
    uint32_t v_acc = 0;
    uint32_t t_acc = 0;

    for (uint8_t i = 0; i < CALIB_SAMPLE_PAIRS; i++)
    {
        if (!adc_read())
        {
            /* Невалидная пара: серия бракуется целиком, OB не трогаем. */
            ui_invalid_selection();
            return;
        }
        v_acc += vrefint_raw_adc;
        t_acc += raw_temperature_adc;
        wait_ms(CALIB_SAMPLE_PAUSE_MS);
    }

    /* Средние с округлением +N/2 (без 32-битного деления в горячем пути —
     * здесь единственный сдвиг по фиксированной степени двойки). */
    uint16_t v_avg = (uint16_t)((v_acc + CALIB_SAMPLE_PAIRS / 2u) >> 5);
    uint16_t t_avg = (uint16_t)((t_acc + CALIB_SAMPLE_PAIRS / 2u) >> 5);

    /* Калибровка в кодах Вrefint (см. adc.h): vc = измеренный код - опорный код.
     * Положительный vc повышает эффективное напряжение (сдвиг e = adc - vc). */
    int16_t vc_delta = (int16_t)v_avg - (int16_t)REF_VREF_CODE;
    int16_t tc_delta = (int16_t)t_avg - (int16_t)REF_TEMP_ADC;

    uint8_t ok = 1;
    if (vc_delta > VC_CLIP_MAX || vc_delta < VC_CLIP_MIN)
        ok = 0;
    if (tc_delta > TC_CLIP_MAX || tc_delta < TC_CLIP_MIN)
        ok = 0;

    /* Отказ не трогает OB: предыдущая калибровка остаётся в силе. */
    if (ok)
    {
        OB_CFG->vc = (int8_t)vc_delta;
        OB_CFG->tc = (int8_t)tc_delta;
        wl_ob_mark_dirty();
        clr_indicator(IND_GRN);
    }
    else
    {
        ui_invalid_selection();
    }
#endif
}

/*******************************************************************************
 *  save_def_ui1 / save_def_ui2
 *
 *  Сохранение текущего шага/режима как значения по умолчанию при включении.
 * Диспетчеризуются через main_op[SAVE_DEF_UI1]/main_op[SAVE_DEF_UI2]
 *  из таблиц: SAVE_DEF_UI1 — ui1_table (5 кликов + HOLD в MODE_ON),
 *  SAVE_DEF_UI2 — ui2_table (тот же жест), оба — eng_table (2/3 клика в OFF).
 *  Не являются частью инженерного меню, поэтому безусловны (как в Proteus84),
 *  а не спрятаны под USE_MENU.
 ******************************************************************************/

/**
 * @brief Общая «мигающая» часть сохранения default: подтвердить сохранение.
 *
 * Выделена из save_def_ui1/2 — обе функции дублировали тело.
 *
 * exaux (UIF_EAUX_ONOFF, меню пользователя п. 9) включён: подтверждение —
 * зелёная вспышка aux_on() (2 × 224 мс, как при разблокировке), основной
 * свет не прерывается (DAC не трогаем). При выключенном exaux — прежняя
 * логика: без подсветки (UIF_OFF_BCKL) подтверждение даётся коротким
 * гашением (blink_light()), иначе — той же зелёной вспышкой.
 * Отказ LSI/AWU (USE_LSI_GUARD): start_aux_cmd() молча выходит, зелёная
 * вспышка не показывается — как у прочих AUX-индикаций (aux_err/aux_dang);
 * фолбэк на гашение света не добавлен ради экономии Flash.
 */
static void save_def_blink(void)
{
    off_auto_repeat();
    /* exaux снимает гашение: подтверждаем зелёной вспышкой (aux_on, 2 × 224 мс),
     * основной свет не прерываем. */
    if (UIF_GET_OFF_BCKL(EE.uif) && !(EE.uif & UIF_EAUX_ONOFF_MASK))
        blink_light();
    else
        clr_indicator(IND_GRN);
}

/** @brief Save current UI1 step as power-on default.
 *
 * Сохраняется запрошенный пользователем шаг (step_user), а не
 * термоограниченный step_tc — иначе при активном лимитере дефолтом
 * стала бы заниженная яркость (симметрично save_def_ui2). */
void save_def_ui1(void)
{
    save_def_blink();
    CFG_SET_UI1(EE, step_user);
}

/** @brief Save current UI2 mode as power-on default. */
void save_def_ui2(void)
{
    save_def_blink();
    UIF_SET_UI2(EE.uif, mode_current);
}

/*******************************************************************************
 *  Engineering menu
 *
 *  Функции объявлены всегда (main_op[]/usr_table ссылаются на них безусловно),
 *  #if USE_MENU гейтит только тело — как slot_batt_ind()/calibration().
 ******************************************************************************/

#if USE_MENU
/** @brief Helper to enter a menu sub-mode and flash current value. */
static void enter_submode(DRIVER_Mode_t mode, uint8_t count)
{
    driver_mode = mode;
    aux_count(count);
}

/** @brief Helper to finish a menu sub-mode: flash new count and return to OFF. */
static void menu_submode_done(void)
{
    aux_count(clicks_count);
    driver_mode = MODE_OFF;
}
#endif

/**
 * @brief Check a click count against the range of one menu setting.
 * @param min_clicks Smallest valid number of clicks.
 * @param max_clicks Largest valid number of clicks.
 * @return true when the current click count is valid.
 *
 * Invalid input is reported before any assignment is made, so the previous
 * setting remains intact instead of being truncated by a bit-field.
 */
#if USE_MENU
static bool menu_clicks_valid(uint8_t min_clicks, uint8_t max_clicks)
{
    if (clicks_count >= min_clicks && clicks_count <= max_clicks)
        return true;

    ui_invalid_selection();
    return false;
}
#endif /* USE_MENU */

/** @brief Enter moonlight level setting mode (engineering menu). */
void enter_ml_mode(void)
{
#if USE_MENU
    enter_submode(MODE_MOON_LEVEL, OB_CFG->ml);
#endif
}

/**
 * @brief Handle a click sequence in any settings sub-mode.
 *
 * Single handler for all menu sub-modes: each mode validates its click
 * range, stores the value and finishes the sub-mode.  Invalid input keeps
 * the previous value and only shows the error indication.
 */
void menu_clickX(void)
{
#if USE_MENU
    /* Диапазоны допустимых кликов по подрежимам: индекс — смещение от
     * MODE_MOON_LEVEL, 0 отсекает режимы без ввода этой формы. */
    static const uint8_t click_max[] = {
        15u, /* MODE_MOON_LEVEL */
        0u,  /* MODE_CTK_A */
        15u, /* MODE_CTK_H */
        0u,  /* MODE_MAGIC */
        3u,  /* MODE_UIS */
        4u,  /* MODE_BM */
#if USE_IND_RGB
        4u,  /* MODE_BT: R/G/B/HBL */
        3u,  /* MODE_BL: R/G/B */
#else
        3u,  /* MODE_BT */
        2u,  /* MODE_BL */
#endif
        2u,  /* MODE_LM_EN */
        4u,  /* MODE_LM_TIME */
#if USE_EX_AUX
        2u,  /* MODE_EAUX */
#endif
    };

    /* The table is positional: keep the enum window and the table length in
     * lockstep so inserting or reordering a sub-mode fails the build instead
     * of silently mapping ranges onto the wrong setting. */
#if USE_EX_AUX
    _Static_assert(MODE_EAUX - MODE_MOON_LEVEL + 1u == sizeof(click_max),
                   "click_max[] must cover MODE_MOON_LEVEL..MODE_EAUX");
#else
    _Static_assert(MODE_LM_TIME - MODE_MOON_LEVEL + 1u == sizeof(click_max),
                   "click_max[] must cover MODE_MOON_LEVEL..MODE_LM_TIME");
#endif

    uint8_t rel = (uint8_t)(driver_mode - MODE_MOON_LEVEL);
    uint8_t max = (rel < sizeof(click_max)) ? click_max[rel] : 0u;

    if (!menu_clicks_valid(1u, max))
    {
        /* The dispatch tables support only UI1=1 and UI2 variants=2/3.  Do not
         * clamp a bad selection: that would silently choose a different UI. */
        if (driver_mode == MODE_UIS && ui_select_from_slot)
        {
            ui_table_idx = ui_save;
            ui_select_from_slot = false;
        }
        driver_mode = MODE_OFF;
        return;
    }

    switch (driver_mode)
    {
    case MODE_MOON_LEVEL:
        OB_CFG->ml = clicks_count;
        wl_ob_mark_dirty();
        break;

    case MODE_CTK_H:
        USRF_SET_TCALIBR(EE.usr, clicks_count);
        break;

    case MODE_BM:
        AUXF_SET_BEACON_MODE(EE.aux, clicks_count - 1u);
        break;

    case MODE_BT:
#if USE_IND_RGB
        AUXF_SET_BEACON_TYPE(EE.aux, clicks_count - 1u);  /* индекс BT_RED..BT_HBL */
#else
        AUXF_SET_BEACON_TYPE(EE.aux, (uint8_t)(1u << (clicks_count - 1u)));
#endif
        break;

    case MODE_BL:
        AUXF_SET_BCKLIGHT_COLOR(EE.aux, clicks_count - 1u);
        break;

    case MODE_UIS:
        ui_save = clicks_count;
        if (ui_select_from_slot)
        {
            /* A slot selection is not inside the user menu, so apply the choice
             * immediately instead of waiting for menu_exit().  The normal
             * 5-second persistence path will save the EE shadow diff. */
            UIF_SET_UI_INDEX(EE.uif, clicks_count);
            ui_table_idx = clicks_count;
            ui_select_from_slot = false;
        }
        break;

    case MODE_LM_EN:
        USRF_SET_LOCK_MIN_EN(EE.usr, (clicks_count == 2u));
        break;

    case MODE_LM_TIME:
        USRF_SET_LOCK_MIN_TIME(EE.usr, clicks_count - 1u);
        break;

#if USE_EX_AUX
    case MODE_EAUX:
        UIF_SET_EAUX_ONOFF(EE.uif, (clicks_count == 2u));
        break;
#endif

    default:
        break;
    }
    menu_submode_done();
#endif
}

/* Верхняя граница ожидания отпускания кнопки после входа/выхода из меню.
 * Пока кнопка держится, FSM в главном цикле ещё не тронул событие — иначе
 * удержание превратилось бы в HOLD уже в новом UI. */
#define MENU_ENTRY_RELEASE_MS   3000u

#if USE_MENU
/** @brief Ждать отпускания кнопки (максимум MENU_ENTRY_RELEASE_MS).
 *  Вызывается после входа/выхода из меню, пока FSM в главном цикле ещё не
 *  тронул событие — иначе удержание попало бы в новый UI как HOLD. */
static void menu_wait_release(void)
{
    uint16_t count = (uint16_t)(MENU_ENTRY_RELEASE_MS / 10u);
    while (Pressed && count--)
        wait_ms(10);
}
#endif /* USE_MENU */

/** @brief Clamp a UI index from EE to a valid dispatch table (1..3).
 *
 * A corrupted/uninitialised EE byte must never select the tactical bypass
 * (0) or a value ui_table_lookup rejects (dead UI, reboot only).
 */
static uint8_t ui_index_clamp(uint8_t idx)
{
    if (idx < 1u || idx > 3u)
        return 1u;
    return idx;
}

/** @brief Exit engineering menu and restore saved UI index/beacon state.
 *
 * Обязательно возвращает driver_mode в MODE_OFF: выход удержанием из
 * подменю (MODE_MOON_LEVEL/BM/BT/BL/UIS/CTK_H) иначе оставил бы режим,
 * для которого в таблицах UI1/UI2 нет записей (мёртвый UI до сброса). */
void menu_exit(void)
{
#if USE_MENU
    ui_select_from_slot = false;
    ui_save = ui_index_clamp(ui_save);
    UIF_SET_UI_INDEX(EE.uif, ui_save);
    ui_table_idx = ui_save;
    menu_beacon_mute = false;
    driver_mode = MODE_OFF;
    hold_guard = Pressed;

    /* Подтверждение выхода: 1 зелёная вспышка 500 мс, затем ожидание
     * отпускания кнопки, чтобы HOLD-повторы не попали в новый UI. */
    menu_entry_flash(1, 500, RED_LED | GRN_LED);
    menu_wait_release();

    /* Применить цвет и состояние подсветки сразу при выходе из меню */
    aux_refresh_backlight();
#endif
}

/* Окно подтверждения непрерывного удержания кнопки при входе в меню после
 * подачи питания (аналог delay_4ms(255) в оригинале Proteus IID: ~1 с
 * удержания суммарно с 0.5 с индикацией). Любое отпускание в любой момент
 * окна немедленно запрещает вход в меню. */
#define MENU_ENTRY_DEBOUNCE_MS  1000u

/**
 * @brief Мигнуть индикаторными светодиодами cnt раз (busy-wait, блокирующе).
 *
 * Подтверждение входа/выхода из инженерного/пользовательского меню.
 * Каждая вспышка: ON on_ms + пауза on_ms.
 * @param cnt     Число вспышек.
 * @param on_ms   Длительность свечения/паузы, мс (0..65535).
 * @param device  Битовая маска LED (RED_LED и/или GRN_LED).
 */
__attribute__((noinline)) void menu_entry_flash(uint8_t cnt, uint16_t on_ms, LED_Bits_t device)
{
    for (uint8_t i = 0; i < cnt; i++)
    {
        if (device & RED_LED) on_red_h();
        if (device & GRN_LED) on_grn_h();
#if USE_IND_RGB
        if (device & BLUE_LED) on_blue_h();
#endif

        wait_ms(on_ms);

        smart_off_leds(device);

        wait_ms(on_ms);
    }
}

/**
 * @brief Непрерывное ожидание удержания кнопки в течение hold_ms.
 *
 * Опрашивает кнопку каждые ~10 мс. Первое же отпускание немедленно
 * прерывает ожидание — вход в меню запрещается навсегда (до перезагрузки),
 * исключая случайное попадание повторного нажатия в окно входа.
 *
 * @param hold_ms Длительность окна непрерывного удержания, мс.
 * @return true  — кнопка удерживалась непрерывно всё окно;
 * @return false — кнопка отпущена хотя бы раз (вход в меню запрещён).
 */
static bool menu_entry_hold_wait(uint16_t hold_ms)
{
    uint16_t count = (uint16_t)(hold_ms / 10u);
    while (count--)
    {
        if (!Pressed) return false;
        wait_ms(10);
    }
    return true;
}

/**
 * @brief Войти в инженерное/пользовательское меню при подаче питания.
 *
 * Вызывается из main() при старте. Сначала на 0.5 с индицирует меню,
 * доступное при текущем напряжении питания (красный — инженерное,
 * зелёный — пользовательское), затем требует НЕПРЕРЫВНОГО удержания кнопки
 * в течение MENU_ENTRY_DEBOUNCE_MS (~1 с; суммарно ~1.5 с с индикацией) и
 * входит в выбранное по напряжению меню (как в оригинале Proteus IID
 * enter_menu()). Любое отпускание в любой момент окна немедленно и
 * безвозвратно запрещает вход в меню — повторное нажатие (например, для
 * включения фонаря) не открывает меню:
 *  - Vbat > ENG_VOLTAGE_MV (4.5 В, стенд/USB) -> инженерное меню, 6 красных;
 *  - иначе (аккумулятор)                          -> меню пользователя, 3 зелёных.
 * Меню хранится только в runtime ui_table_idx (session-only); выход/перезагрузка
 * возвращают обычный UI. EE.uif.ui_index перед входом сохраняется в ui_save.
 */
void enter_menu_at_boot(void)
{
#if USE_MENU
    /* Выбор меню по напряжению (ADC уже готов, см. main). */
    bool is_eng = voltage_ok && (vrefint_adc < MV_GE(ENG_VOLTAGE_MV));

    /* Индикация доступного меню до опроса кнопки: 0.5 с. */
    menu_entry_flash(1, 500, is_eng ? RED_LED : GRN_LED);

    /* Непрерывное удержание ~1 с после вспышки; отпускание в любой момент
     * окна отменяет вход. */
    if (!menu_entry_hold_wait(MENU_ENTRY_DEBOUNCE_MS)) return;

    ui_save = UIF_GET_UI_INDEX(EE.uif);
    menu_beacon_mute = true;
    stop_aux_if(IDM_BEACON, true);

    ui_table_idx = is_eng ? ENG_MENU_IND : USR_MENU_IND;
    menu_entry_flash(is_eng ? 6 : 3, is_eng ? 50 : 100,
                     is_eng ? RED_LED : GRN_LED);

    /* Ждём отпускания кнопки, чтобы FSM (button_tick) не принял удержание за
     * свежее нажатие и не выполнил HOLD -> MENU_EXIT при первом же тике.
     * Если кнопка всё ещё зажата (таймаут ожидания), hold_guard подавит
     * первый HOLD-реплей catch-up последовательности. */
    menu_wait_release();
    hold_guard = Pressed;
#endif
}

/** @brief Enter temperature calibration (chtk) mode. */
void enter_chtk_mode(void)
{
#if USE_MENU
    enter_submode(MODE_CTK_H, USRF_GET_TCALIBR(EE.usr));
#endif
}

/**
 * @brief Show a red indication for an invalid user-menu selection.
 *
 * Unconditional three red flashes (aux_reject): independent of the exaux
 * flag, so invalid input is always reported — all menu sub-modes,
 * calibration() and the magic slot picker/assigner.  Kept public because
 * the dispatch table owns the magic-slot range check, while LED control
 * belongs to this UI module.
 */
void ui_invalid_selection(void)
{
    off_auto_repeat();
    aux_reject();
}

/*******************************************************************************
 *  User settings: beacon / backlight / UI select / magic slots
 ******************************************************************************/

/** @brief Toggle external aux mode (magic slot). */
void slot_eauxmode(void)
{
#if USE_EX_AUX
    slot_toggle_ack(&EE.uif, UIF_EAUX_ONOFF_SHIFT);
#endif
}

/** @brief Toggle IPS mode. */
void slot_ipsmode(void)
{
#if USE_MENU
    slot_toggle_ack(&EE.usr, USRF_ID_PLUS_SID_SHIFT);
#endif
}

/** @brief Enter beacon mode selection (user menu). */
void enter_bm_mode(void)
{
#if USE_MENU
    enter_submode(MODE_BM, (uint8_t)(AUXF_GET_BEACON_MODE(EE.aux) + 1u));
#endif
}

/** @brief Enter beacon type selection (user menu). */
void enter_bt_mode(void)
{
#if USE_MENU
#if USE_IND_RGB
    enter_submode(MODE_BT, (uint8_t)(AUXF_GET_BEACON_TYPE(EE.aux) + 1u));
#else
    enter_submode(MODE_BT, (uint8_t)((AUXF_GET_BEACON_TYPE(EE.aux) >> 1) + 1u));
#endif
#endif
}

/** @brief Enter backlight color selection (user menu). */
void enter_bl_mode(void)
{
#if USE_MENU
    enter_submode(MODE_BL, (uint8_t)(AUXF_GET_BCKLIGHT_COLOR(EE.aux) + 1u));
#endif
}

/** @brief Enter UI selection mode (user menu). */
void enter_uis_mode(void)
{
#if USE_MENU
    enter_submode(MODE_UIS, ui_save);
#endif
}

/** @brief Enter lockout min-light enable/disable configuration (user menu). */
void enter_lm_en_mode(void)
{
#if USE_MENU
    enter_submode(MODE_LM_EN, USRF_GET_LOCK_MIN_EN(EE.usr) ? 2u : 1u);
#endif
}

/** @brief Enter lockout min-light duration configuration (user menu). */
void enter_lm_time_mode(void)
{
#if USE_MENU
    enter_submode(MODE_LM_TIME, (uint8_t)(USRF_GET_LOCK_MIN_TIME(EE.usr) + 1u));
#endif
}

#if USE_EX_AUX
/** @brief Enter extended aux voltage warning toggle (user menu). */
void enter_eaux_mode(void)
{
#if USE_MENU
    enter_submode(MODE_EAUX, UIF_GET_EAUX_ONOFF(EE.uif) ? 2u : 1u);
#endif
}
#endif

/*******************************************************************************
 *  Magic slots
 ******************************************************************************/

/** @brief Enter magic slot selection mode (2 short orange cues). */
void enter_magic_mode(void)
{
#if USE_MAGIC_SLOTS
    driver_mode = MODE_MAGIC;
    aux_magic_cue(false);
#else
    (void)0;
#endif
}

/** @brief Exit magic slot mode to user-menu level 1 (1 long orange cue). */
void exit_magic_mode(void)
{
#if USE_MAGIC_SLOTS
    off_auto_repeat();
    driver_mode = MODE_OFF;
    aux_magic_cue(true);
#else
    (void)0;
#endif
}

/**
 * @brief Select a magic slot by current click count.
 *
 * Enters the slot programming mode and shows the picked slot as
 * N red flashes followed by M green flashes (M = function currently
 * stored in slot N).  Unlike enter_submode(), the stored value is not
 * re-flashed by aux_count(): the two-part magic indication replaces it.
 */
void select_slot(void)
{
#if USE_MAGIC_SLOTS
    uint8_t slot = clicks_count - 1u;
    driver_mode = (DRIVER_Mode_t)(MODE_SLOT01 + slot);
    aux_magic_slot_info(clicks_count, slot_get(slot));
#else
    (void)0;
#endif
}

/** @brief Store click count into currently selected slot. */
void slotN_clickX(void)
{
#if USE_MAGIC_SLOTS
    uint8_t slot = driver_mode - MODE_SLOT01;
    if (!menu_clicks_valid((uint8_t)SLOT_OP_FIRST,
                           (uint8_t)SLOT_OP_LAST))
    {
        /* Keep the old assignment and return to the slot picker. */
        driver_mode = MODE_MAGIC;
        return;
    }

    aux_count(clicks_count);
    slot_set(slot, clicks_count);
    driver_mode = MODE_MAGIC;
#else
    (void)0;
#endif
}

/**
 * @brief Enter quick UI selection from a magic slot.
 *
 * The slot action reuses MODE_UIS/menu_clickX, but switches the dispatcher to
 * the user-settings table for the duration of the 1/2/3-click selection.
 */
void slot_ui_select(void)
{
#if USE_MAGIC_SLOTS
    ui_save = ui_table_idx;
    ui_select_from_slot = true;
    /* A slot may be assigned to a HOLD gesture.  Suppress the first HOLD
     * repeat in MODE_UIS until that original physical hold is released. */
    hold_guard = Pressed;
    ui_table_idx = USR_MENU_IND;
    driver_mode = MODE_UIS;
    aux_count(ui_save);
#else
    (void)0;
#endif
}

/*******************************************************************************
 *  UI2 helpers and actions
 ******************************************************************************/

/** @brief Convert UI2 mode index to brightness step.
 *
 * noinline: вызывается из нескольких горячих путей (тактический кламп,
 * set_curri, adc/aux); одиночная копия с jal дешевле, чем встроенные
 * копии индексации modes[] — LTO иначе дублирует их по месту. */
__attribute__((noinline)) uint16_t get_stepi(uint8_t index)
{
    return modes[index];
}

/** @brief Clamp mode to voltage-limited ceiling (каскад защиты по
 * напряжению ведёт volt_stop_mode вслед за mode_current). */
static __attribute__((noinline)) uint8_t get_up_mode(uint8_t mode)
{
    return MIN(volt_stop_mode, mode);
}

/** @brief Set brightness for a UI2 mode with fast soft-start. */
void set_curri(uint8_t cmode)
{
    set_current(get_stepi(cmode), SS_FAST);
}

/** @brief Enter given mode (internal helper). */
static __attribute__((noinline)) void on_mode(uint8_t m)
{
    ps.use_prev = false;
    on_driver();
    set_curri(m);
}

/** @brief Go to moon mode (UI2). */
void on_moon_ui2(void)
{
    mode_current = CMODE_MOON;
    on_mode(mode_current);
}

static void on_mode_clamped(uint8_t req)
{
    uint8_t clamped = get_up_mode(req);
    if (clamped < req)
        aux_err_now();
    mode_current = clamped;
    on_mode(mode_current);
}

/** @brief Go to minimum mode (UI2, voltage-clamped). */
void on_min_ui2(void)
{
    on_mode_clamped(CMODE_MIN);
}

/** @brief Go to memorised/default mode (UI2, voltage-clamped). */
void on_xmode_ui2(void)
{
    uint8_t req = UIF_GET_USE_MEMORY(EE.uif) ? mode_default : UIF_GET_UI2(EE.uif);
    on_mode_clamped(req);
}

/** @brief Cycle up to next mode (UI2). */
void mode_up_ui2(void)
{
    ps.use_prev = false;
    uint8_t up_mode = get_up_mode(CMODE_MAX);
    if (mode_current < up_mode)
        mode_current++;
    else
    {
        /* Увеличение яркости заблокировано потолком по напряжению
         * (up_mode < CMODE_MAX): сигнализируем ERRO_RED и выполняем
         * wrap на минимум, как раньше. Wrap при здоровой батарее
         * (up_mode == CMODE_MAX) остаётся беззвучным. */
        if (up_mode < CMODE_MAX)
            aux_err_now();
        if (mode_current != CMODE_MOON)
            mode_current = CMODE_MIN;
    }
    set_curri(mode_current);
}

/** @brief Find next mode down, dynamically accounting for thermal limiter. */
static uint8_t get_mode_down_ui2(void)
{
    if (mode_current > CMODE_MID && limiter > 0)
    {
        uint16_t cur = get_step_tc(step_user);
        for (uint8_t m = mode_current - 1; m > CMODE_MIN; m--)
        {
            if (modes[m] < cur)
                return m;
        }
        return CMODE_MIN;
    }

    return mode_current - 1;
}

/** @brief Cycle down to previous mode (UI2). */
void mode_down_ui2(void)
{
    if (mode_current > CMODE_MIN)
    {
        ps.use_prev = false;
        mode_current = get_mode_down_ui2();
        set_curri(mode_current);
    }
}

/** @brief Step down (wrap-around) in UI2. */
void step_down_ui2(void)
{
    if (mode_current != CMODE_MOON)
    {
        ps.use_prev = false;
        if (mode_current > CMODE_MIN)
        {
            mode_current = get_mode_down_ui2();
        }
        else
        {
            uint8_t top = get_up_mode(CMODE_MAX);
            if (top < CMODE_MAX)      /* wrap вверх урезан по напряжению */
                aux_err_now();
            mode_current = top;
        }
        set_curri(mode_current);
    }
}

/** @brief Toggle turbo (max mode) with prev-mode recall (UI2). */
void on_turbo_ui2(void)
{
    if (mode_current == CMODE_MOON) return;

    if (!ps.use_prev)
    {
        ps.use_prev = true;
        ps.start = on_driver();
        ps.pr_step = mode_current;
        mode_current = get_up_mode(CMODE_TURBO);
        /* Турбо = максимум: сигнализируем при любом клампе по напряжению,
         * независимо от предыдущего состояния драйвера (фикс «индикация
         * через раз»: прежний гейт !ps.start подавлял сигнал при включении
         * турбо из OFF, а сравнение с pr_step не срабатывало, когда
         * предыдущим режимом был CMODE_OFF/MOON). */
        if (mode_current < CMODE_TURBO)
            aux_err_now();
        set_curri(mode_current);
    }
    else
    {
        ps.use_prev = false;
        if (ps.start)
        {
            mode_current = CMODE_OFF;
            off_driver(true, SS_FAST);
        }
        else
        {
            mode_current = ps.pr_step;
            set_curri(mode_current);
        }
    }
}

/*******************************************************************************
 *  Tactical mode
 ******************************************************************************/

/** @brief Handle tactical momentary mode (press = on, release = off).
 *
 * Грань-триггерный режим: DAC/I2C пишутся только при смене состояния
 * кнопки, а не каждый 6 мс тик (ранее set_current/OFF_POWER вызывались
 * непрерывно, в т.ч. по выключенному питанию драйвера). */
static void handle_tactical(void)
{
    if (Pressed)
    {
        if (driver_mode != MODE_ON)
        {
            on_driver();

            /* Разовый пересчёт термолимитера на свежем показании: off_driver()
             * обнулил limiter, и первый тик 30 Гц придёт только через 33 мс. */
            scan_limiters();

            /* Потолки применяются ДО первой записи DAC, иначе моментарка
             * вспыхивает на полном уровне и лишь затем проседает.  Термочасть
             * учтётся внутри set_current() через get_step_tc(). */
            uint16_t tgt = step_tactic ? step_tactic : step_default;
            uint16_t cap = get_stepi(mode_current);
            if (tgt > cap)
                tgt = cap;
            set_current(tgt, SS_NO);
        }
    }
    else if (driver_mode != MODE_OFF)
    {
        off_driver(false, SS_NO);
    }
}

/** @brief Initialise UI state variables. */
void ui_init(void)
{
    memset(&ps, 0, sizeof(ps));
    stop_bit = false;
    direction = DIR_UP;
    ui1_was_pressed = false;
    ui_select_from_slot = false;
    hold_guard = false;
    /* Каскад защиты по напряжению (mode_current) стартует без ограничений:
     * CMODE_TURBO = потолок MAX_STEP. CMODE_OFF здесь нельзя — в UI1
     * первое включение (on_xmode_ui1) не трогает mode_current, и scan_voltage()
     * клампил бы яркость к get_stepi(0)=modes[0]=0 (свет не горит + ложные
     * ERRO_RED в step_up_ui1). Дискретные UI2/UI3 задают режим сами. */
    mode_current = CMODE_TURBO;
    ui_table_idx = ui_index_clamp(UIF_GET_UI_INDEX(EE.uif));
    step_default = CFG_GET_UI1(EE);   // восстановить сохранённую яркость
    mode_default = UIF_GET_UI2(EE.uif);   // восстановить сохранённый режим
    step_tactic = 0;                 // турбо-память моментарки не переживает сброс
    aux_refresh_backlight();
}

/**
 * @brief Main UI process — tick at 160 Hz.
 *
 * Handles tactical mode bypass, long-click/max-clicks per UI,
 * hold timing, direction timeout, and dispatches button events via
 * ui_table_lookup.
 */
void ui_process(void)
{
    if (hold_guard && !Pressed)
        hold_guard = false;

    /* Temporary CMODE_MIN light countdown in lockout mode */
    if (driver_mode == MODE_BLOCK_LIGHT)
    {
        if (lock_light_ticks > 0)
        {
            lock_light_ticks--;
            if (lock_light_ticks == 0)
            {
                lock_light_off();
            }
        }
    }

    uint8_t ui_idx = ui_table_idx;

    /* Tactical mode bypasses FSM events entirely */
    if (ui_idx == 0)
    {
        handle_tactical();
        return;
    }

    /* Long-click and HOLD timing per UI.  Применяются один раз при смене
     * ui_table_idx, а не каждый тик.  UI2 repeats a mode change only
     * after the previous fast soft-start has had time to finish. */
    if (ui_idx != ui_cfg_idx)
    {
        ui_cfg_idx = ui_idx;

        if (ui_idx == 1)
        {
            button_set_long_click_ticks(BTN_LONG_CLICK_TICKS);
            button_set_hold_ticks(BTN_HOLD_TICKS);
        }
        else if (ui_idx == 2)
        {
            button_set_long_click_ticks(LONG_PRESS_TIME_UI2);
            button_set_hold_ticks(VERY_LONG_PRESS_UI2);
            button_set_repeat_ticks(VERY_LONG_PRESS_UI2);
        }
        else if (ui_idx == 3)
        {
            button_set_long_click_ticks(VERY_LONG_PRESS_UI2);
            button_set_hold_ticks(VERY_LONG_PRESS_UI2);
            button_set_repeat_ticks(VERY_LONG_PRESS_UI2);
        }
        else
            button_set_long_click_ticks(VERY_LONG_PRESS_UI2);

        /* Max clicks per UI */
        if (ui_idx == 5 || ui_idx == 6)
            button_set_max_clicks(BTN_MAX_CLICKS_MENU);
        else
            button_set_max_clicks(BTN_MAX_CLICKS);
    }

    /* The AVR scanner flipped direction on every physical release, including
     * a release after HOLD.  BTN_EVT_RELEASED deliberately excludes held
     * presses, so this must be an edge check outside event dispatch. */
    bool pressed = Pressed;
    if (ui_idx == 1 && ui1_was_pressed && !pressed)
    {
        direction ^= 0x01;
        bt_r_time = 0;
    }
    /* Direction timeout for UI1 */
    if (!pressed)
    {
        if (bt_r_time < 0xFF) bt_r_time++;
        if (bt_r_time >= DIRECTION_TIMEOUT_UI1) direction = DIR_UP;
    }
    else
    {
        bt_r_time = 0;
    }
    ui1_was_pressed = (ui_idx == 1) && pressed;

    /* Consume pending button event */
    const btn_evt_t *evt = button_get_event();
    if (!evt) return;

    clicks_count = evt->clicks;
    tick_5s_reset();

    switch (evt->type)
    {
        case BTN_EVT_PRESSED:
            /* В режимах блокировки работает только жест разблокировки;
             * каждое нажатие подтверждается красной вспышкой DANG_RED. */
            if (driver_mode == MODE_BLOCK || driver_mode == MODE_BLOCK0 ||
                driver_mode == MODE_BLOCK_ON || driver_mode == MODE_BLOCK_LIGHT)
            {
                aux_dang();
            }
            if (ui_idx == 1)
            {
                /* Потолок рампинга обновляется каскадом в scan_voltage()
                 * (mode_current); здесь — лишь направление авто-рампа по
                 * текущему потолку. */
                stop_aux_if(IDM_BEACON, false);
                if (step_user >= max_step || step_tc >= max_step) direction = DIR_DOWN;
            }
            break;

        case BTN_EVT_RELEASED:
            stop_bit = false;
            ui_table_lookup(driver_mode, evt, false);
            break;

        case BTN_EVT_HOLD:
        {
            uint8_t prev_mode = driver_mode;

            /* Удержание, которым был вызван slot/меню (или вход в меню при
             * старте), не должно попадать в новый UI как HOLD-repeat. */
            if (hold_guard)
                break;

            ui_table_lookup(driver_mode, evt, false);

            /* Hold in a slot programming mode -> full magic-mode exit
             * to user-menu level 1 */
            if (driver_mode >= MODE_SLOT01 && driver_mode <= MODE_SLOT10
                && prev_mode == driver_mode)
            {
                exit_magic_mode();
            }

            /* UI1 hold speed: first hold from OFF -> pause; ON -> fastest
             * repeat (FASTEST_RAMP_REPEAT_UI1; never 0, which would disable
             * repetition in button.c). */
            if (ui_idx == 1 && prev_mode == MODE_OFF && evt->clicks == 0)
                button_set_repeat_ticks(LONG_HOLD_RAMP_PAUSE_UI1);
            else if (ui_idx == 1 && prev_mode == MODE_ON)
                button_set_repeat_ticks(FASTEST_RAMP_REPEAT_UI1);
            break;
        }

        case BTN_EVT_CLICK_SEQ:
            /* UI2 handles long clicks on release.  Do not dispatch the same
             * long gesture again when its click-sequence timeout expires. */
            if (UI_IS_DISCRETE(ui_idx) && evt->long_mask)
                break;
            ui_table_lookup(driver_mode, evt, true);
            break;

        default:
            break;
    }
}
