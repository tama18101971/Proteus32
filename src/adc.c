// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file adc.c
 * @brief ADC driver for NTC temperature and Vbat measurement
 *
 * ADC1 configuration:
 *   - Mode: Independent, software trigger
 *   - Regular: channel 3 (NTC on PD2), 57 sample clocks
 *   - Injected: Vrefint (channel 8), 30 sample clocks
 *   - Auto-injection after regular conversion
 *
 * Pin config:
 *   PD2 — analog input (NTC divider top node)
 *   PD3 — output PP 50 MHz, artificial "GND" for divider bottom leg
 *         Divider: Vdd -> NTC -> PD2 -> R -> PD3.
 *         PD3 = 0 (GND) — divider active, NTC measured on PD2
 *         PD3 = 1 — divider chain broken, no current draw
 *
 * Voltage: считается в кодах Vrefint, mV = (1200 * 1024) / vrefint_adc
 * вычисляется только для отладки (vbat_to_mv).
 * Temperature: binary search + linear interpolation in termo_table
 *
 * Power saving: adc_stop() disables clock and sets GPIO to Hi-Z
 *

 * Ported from Proteus84 (AVR) — scan_voltage() is the equivalent of
 * AVR adc.c:scan_voltage() with limiter[2][6] and step-down logic.
 */

#include "adc.h"
#include "ch32v00x.h"
#include "proteus_config.h"
#include "debug.h"
#include "ui.h"
#include "app_data.h"
#include "ob.h"
#include "aux_leds.h"
#include "dac.h"
#include "timers.h"
#include "awu.h"
#include "led_gpio.h"
#include "limiters.h"


/* Напряжение целиком в кодах Vrefint: vbat_mv = floor(1228800/vrefint_adc).
 * Горячий путь (scan_voltage и др.) работает с vrefint_adc и кодовыми
 * порогами, без единого деления.  mB нужны только для отладочного вывода
 * (vbat_to_mv()). */
uint16_t vrefint_adc = 0;    /* код Vrefint после EMA (обновляется в adc_read) */

/* Последний проверенный СЫРОЙ код Vrefint (до EMA). Используется
 * аварийным backstop глубокого разряда (UV_DEEP_*) и отсечением 2.70 В
 * на минимальном режиме (swt_cut[0]): EMA по построению несёт переходный
 * лаг ~2^EMA_SHIFT отсчётов (16 при 30 Гц — ~0.5 с, в термо-сне AWU_4S —
 * до ~64 с) и мёртвую зону до 8 кодов для медленно растущего кода, поэтому
 * необратимые пороги сравнивают именно raw («из коробки», выбросы гасятся
 * счётчиками vdeep_count / voff_count_off), а фильтр обслуживает плавное
 * регулирование (потолок/каскад/предупреждения, без гонки raw/EMA на
 * последнем шаге спуска — гейт at_min задаётся состоянием каскада).
 * Второй потребитель — calibration(): усредняет сырые коды серии свежих
 * пар, не завися от состояния фильтра. */
uint16_t vrefint_raw_adc;
bool voltage_ok = false;     /* false = нет валидной свежей выборки (сбой/таймаут) */
int16_t temperature_c = 0;
uint16_t raw_temperature_adc = 0; // сырое значение температуры с АЦП (обновляется в adc_read)

uint8_t volt_stop_mode = CMODE_TURBO;

#if USE_EX_AUX
/** @brief Voltage thresholds for extended aux warning (Vrefint codes, ascending).
 *  ex_lvls[0] = SLOW (3.4 V), [1] = MEDIUM (3.2 V), [2] = FAST (3.0 V). */
static const uint16_t ex_lvls[3] = {
    MV_LT(3400),
    MV_LT(3200),
    MV_LT(3000)
};

/**
 * @brief Extended aux voltage warning check.
 * @param eff_vcode Calibrated Vrefint code (vcode - vc).
 *
 * Compares effective voltage against three thresholds and triggers
 * progressively more urgent blink patterns via start_exaux_voltage()
 * (FAST = double flash ~2s, MEDIUM/SLOW = single flash 4s/8s).
 * Only active when eaux_onoff is set and driver is in MODE_ON.
 */
static void exaux(int32_t eff_vcode)
{
	if (aux_is_active()) return;

    if (!UIF_GET_EAUX_ONOFF(EE.uif) || (driver_mode != MODE_ON))
    {
        if (vwarning != VWARNING_NONE)
        {
            vwarning = VWARNING_NONE;
            stop_aux_if(IDM_VWARNING, false);
        }
        return;
    }

    if (eff_vcode >= ex_lvls[2])       vwarning = VWARNING_FAST;
    else if (eff_vcode >= ex_lvls[1])  vwarning = VWARNING_MEDIUM;
    else if (eff_vcode >= ex_lvls[0])  vwarning = VWARNING_SLOW;
    else                                vwarning = VWARNING_NONE;

    /* Обработчик здесь никогда не активен (ранний return выше): ненулевой
     * уровень — (пере)запуск (стартеры сами зовут off_aux_cmd(false)),
     * NONE — stop (no-op, если не бежит). Отдельный vwarning_old не нужен. */
    if (vwarning != VWARNING_NONE)
        start_exaux_voltage((WARNING_Fr_t)vwarning);
    else
        stop_aux_if(IDM_VWARNING, false);
    }
#endif

/* Таймаут циклов опроса флагов/битов АЦП (защита от зависания при сбое).
 * 6000 итераций ≈ 1–2 мс (тело с чтением регистра ~6–8 тактов, см.
 * proteus_config.h) — запас ×40+ к типовым ~25 мкс преобразования;
 * прежние 100000 итераций (~17–25 мс) были избыточны (audit L2). */
#define ADC_WAIT_TIMEOUT SPIN_LOOPS_MS(1)

/* ============================================================
 * EMA-фильтр (Exponential Moving Average)
 * ============================================================
 * Формула: avg += round_half_up((raw - avg) >> shift)
 * Размер: 2 байта (static uint16_t), без буфера.
 * Скорость: 1 вычитание + 1 сдвиг + 2 сложения на отсчёт.
 * Погрешность: симметричное округление ((diff + 2^(shift-1)) >> shift)
 * устраняет одностороннее смещение усечения: установившаяся ошибка
 * становится знакопеременной ±(2^(shift-1) - 1) (±7 кодов при shift=4,
 * ~±60 мВ при 3.0-3.4 В) вместо одностороннего отставания до 15 кодов
 * (~100-140 мВ оптимизма), из-за которого потолок яркости, exaux и
 * гистерезис маяка срабатывали позже истинного порога. */
static uint16_t ema_avg;
static bool ema_seeded;
static bool adc_ready;

/** @brief Clear the EMA filter (first sample seeds it unfiltered). */
static void ema_clear(void)
{
    ema_avg = 0;
    ema_seeded = false;
}

/** @brief Update EMA filter with new raw sample. */
uint16_t ema_update(uint16_t raw)
{
    if (!ema_seeded)
    {
        ema_avg = raw;
        ema_seeded = true;
        return raw;
    }

    int16_t diff = (int16_t)raw - (int16_t)ema_avg;
    /* Round-half-up: арифметический сдвиг после прибавления полшага
     * даёт floor(diff/2^shift + 0.5) — округление к ближайшему.
     * diff + 8 укладывается в int16_t во всём диапазоне 10-битных кодов.
     * Плавный переходный лаг EMA (~2^shift отсчётов) сохраняется по
     * построению фильтра — от его устранения защищает raw-канал. */
    ema_avg = (uint16_t)(ema_avg +
                         ((diff + (1 << (EMA_SHIFT - 1))) >> EMA_SHIFT));
    return ema_avg;
}
#if defined(UART_DEBUG) || defined(PRINT_ADC)

/* Таблица ADC-кодов для NCP18XH103F03RB (схема D с Rpar=77.3k) */
/* Диапазон: -20...+80°C, шаг 1°C, значения возрастают при нагреве. */
/* Сжато до 8-битных дельт, по 2 в ниббл: соседние дельты <= 14, 100 дельт
 * укладываются в 50 байт вместо 101 x uint16 = 202 B.  Потребитель —
 * только отладочный вывод temperature_c; защита/термо-лимитер работают
 * в кодах АЦП и эту таблицу не используют. */
#define TERMO_BASE_ADC    130u  /* код АЦП на -20°C (бывший termo_table[0]) */
#define TERMO_DELTA_COUNT 100u

static const uint8_t termo_table[] = {
    0xED, 0xED, 0xED, 0xED, 0xED,   /* 13,14 x5 */
    0x77, 0x77, 0x77, 0x77, 0x77,   /*  7, 7 x5 */
    0x87, 0x87, 0x87, 0x87, 0x87,   /*  7, 8 x5 */
    0x99, 0x98, 0x99, 0x98, 0x99,   /* 9,9 / 8,9 чередование */
    0x89, 0x99, 0x89, 0x89, 0x99,
    0x77, 0x77, 0x77, 0x77, 0x76,
    0x77, 0x76, 0x77, 0x77, 0x76,
    0x67, 0x65, 0x56, 0x66, 0x65,
    0x56, 0x54, 0x45, 0x55, 0x54,
    0x55, 0x55, 0x56, 0x55, 0x55,
};

/**
 * @brief Calculate temperature from ADC value (linear scan over deltas).
 * @param adcValue Raw or tc-corrected 10-bit NTC ADC code (0..1023).
 * @return Temperature in tenths of °C, -200..800 (integer °C granularity).
 */
int16_t calc_temperature(uint16_t adcValue)
{
    if (adcValue <= TERMO_BASE_ADC)
        return TEMPERATURE_TABLE_START;

    uint16_t v = TERMO_BASE_ADC;
    uint16_t i = 0;

    for (; i < TERMO_DELTA_COUNT; i++)
    {
        uint8_t d = (uint8_t)((i & 1u) ? (termo_table[i >> 1] >> 4)
                                         : (termo_table[i >> 1] & 0x0Fu));
        uint16_t nv = (uint16_t)(v + d);
        if (adcValue < nv)
            break;
        v = nv;
    }

    return TEMPERATURE_TABLE_START + (int16_t)(i * TEMPERATURE_TABLE_STEP);
}

#endif /* defined(UART_DEBUG) || defined(PRINT_ADC) */

/**
 * @brief Apply tc calibration offset to raw temperature ADC.
 * @return Corrected ADC value (clamped to ADC_MIN_VAL..ADC_MAX_VAL).
 */
uint16_t get_exact_temp_adc(void)
{
    int16_t v = (int16_t)raw_temperature_adc - (int16_t)OB_CFG->tc;
    if (v < ADC_MIN_VAL) v = ADC_MIN_VAL;
    if (v > ADC_MAX_VAL) v = ADC_MAX_VAL;
    return (uint16_t)v;
}

/*********************************************************************
 * @fn      ADC_Function_Init
 *
 * @brief   Инициализирует ADC для измерения температуры NTC.
 *
 * @details
 * - Настройка GPIO PD2 как аналогового входа (NTC)
 * - Настройка GPIO PD3 как искусственной земли нижнего плеча делителя (AIN)
 * - Включение режима автоматической инъекции (Regular + Injected)
 * - Регулярное преобразование: канал 3 (NTC), 57 тактов АЦП
 * - Инжектированное преобразование: Vrefint (канал 8), 30 тактов АЦП
 * - Калибровка ADC перед началом измерений
 *
 * @return  none
 */
void adc_init(void)
{
    adc_ready = false;
    voltage_ok = false;
    // 1. Включаем тактирование GPIOD и ADC1
    RCC->APB2PCENR |= (1 << 5) | (1 << 9); // GPIOD(bit5) | ADC1(bit9)

    // 2. Делим PCLK2 на 4 для ADC (биты [15:14] = 0b01)
    RCC->CFGR0 = (RCC->CFGR0 & ~(0x3 << 14)) | (0x1 << 14);

    // 3. PD2 — аналоговый вход (NTC), PD3 — Push-Pull 50MHz (делитель)
    GPIOD->CFGLR = (GPIOD->CFGLR & ~(0xFF << 8)) | (0x3 << 12);
    GPIOD->BSHR = (1 << 3);  // PD3 = 1, делитель обесточен

    // 5. Сброс ADC1 через RCC (как делает SDK)
    RCC->APB2PRSTR |= (1 << 9);  // ADC1RST = 1
    RCC->APB2PRSTR &= ~(1 << 9); // ADC1RST = 0

    // 6. CTLR1: Independent mode, CALVOLSELECT=50% (бит 25), JAUTO (бит 10)
    ADC1->CTLR1 = (1 << 25) | (1 << 10);

    // 7. CTLR2: EXTSEL=7 (0x000E0000), EXTTRIG (бит 20), ADON (бит 0)
    ADC1->CTLR2 = 0x001E0001;

    // 8. RSQR1: L[3:0]=0 (1 канал в регулярной последовательности)
    ADC1->RSQR1 = 0;

    // 9. RSQR3: SQ1 = канал 3 (NTC на PD2)
    ADC1->RSQR3 = 3;

    // 10. SAMPTR2: время семплирования регулярного канала SQ1=CH3(NTC)
    ADC1->SAMPTR2 = (5 << 9) | (3 << 24);

    // 11. ISQR: JL=0 (1 инжектированный канал), JSQ1 = 8 (Vrefint на CH32V003)
    ADC1->ISQR = 8 << 15;

    /* Время выборки инжектированного Vrefint (канал 8) задаётся полем SMP8
     * в SAMPTR2 (ниже, код 3 = 28.5 циклов). Запись в SAMPTR1 была
     * ошибочной: этот регистр обслуживает каналы 10..15, которых на
     * CH32V003 нет. */

    // 12. Задержка после включения ADC
    for (volatile int i = 0; i < 1000; i++)
        ;

    // 13. Сброс калибровки (RSTCAL = бит 3 в CTLR2) — с таймаутом
    uint32_t timeout = ADC_WAIT_TIMEOUT;
    ADC1->CTLR2 |= (1 << 3);
    while (ADC1->CTLR2 & (1 << 3))
        if (!--timeout)
            return;

    // 14. Калибровка ADC (CAL = бит 2 в CTLR2) — с таймаутом
    timeout = ADC_WAIT_TIMEOUT;
    ADC1->CTLR2 |= (1 << 2);
    while (ADC1->CTLR2 & (1 << 2))
        if (!--timeout)
            return;

    adc_ready = true;
    ema_clear();
}

/**
 * @brief Perform one verified ADC read: NTC temperature + Vrefint -> Vbat.
 *
 * Powers the NTC divider (PD3=0), waits for settling, starts regular+injected
 * conversion, reads results, then powers down the divider (PD3=1).
 * Updates raw_temperature_adc, vrefint_adc, voltage_ok, temperature_c
 * only after both
 * conversions complete successfully.
 *
 * @note The ADC is left running by every sampling path; main()'s sleep block
 * is the only place that powers it down, immediately before STANDBY, and
 * every wake re-initialises it.  A helper that stops the ADC itself must
 * re-initialise it before the next sample: a powered-down ADC would time out
 * and publish the sentinel code instead of a measurement.
 * @return true if a fresh NTC/Vrefint pair was committed, false otherwise.
 */
bool adc_read(void)
{
    bool regular_ready;
    bool injected_ready;

    /* A new conversion invalidates the previous sample until the complete
     * NTC/Vrefint pair passes all acquisition checks below. */
    voltage_ok = false;
    if (!adc_ready)
        return false;

    // Включаем делитель напряжения: PD3 = 0 ("земля" нижнего плеча, ток через NTC течёт)
    GPIOD->BCR = (1 << 3);

    // Задержка после подключения делителя.
    for (volatile int i = 0; i < 170; i++)
        ;

    // Сбрасываем только флаги EOC (бит1) и JEOC (бит2), запись 0 в STATR сбрасывает бит.
    // Остальные биты регистра не трогаем (записываем 1 = "оставить как есть").
    ADC1->STATR &= ~((1 << 1) | (1 << 2));

    // Запуск регулярного преобразования (EXTTRIG + SWSTART = биты 20+22 в CTLR2)
    ADC1->CTLR2 |= 0x00500000;

    // Ожидаем завершения регулярного преобразования (EOC, бит 1), с таймаутом
    uint32_t timeout = ADC_WAIT_TIMEOUT;
    while (!(ADC1->STATR & (1 << 1)) && --timeout)
        ;
    regular_ready = (ADC1->STATR & (1 << 1)) != 0U;

    // Ожидаем завершения инжектированного преобразования (JEOC, бит 2), с таймаутом
    timeout = ADC_WAIT_TIMEOUT;
    while (!(ADC1->STATR & (1 << 2)) && --timeout)
        ;
    injected_ready = (ADC1->STATR & (1 << 2)) != 0U;

    // Отключаем делитель напряжения: PD3 = 1 (ток через делитель не течёт, экономия заряда)
    GPIOD->BSHR = (1 << 3);

    /* Never pass a previous ADC register value to the thermal or voltage
     * controllers.  A fresh NTC rail value is valid data and is deliberately
     * not rejected here: the thermal limiter owns that failsafe decision. */
    if (!regular_ready || !injected_ready)
        return false;

    uint16_t new_raw_temperature_adc = ADC1->RDATAR;
    uint16_t vrefint_raw = ADC1->IDATAR1;

    /* A 1S cell produces roughly 2.4..5.1 V in this measurement path
     * (Vrefint codes 240..512).  Codes above 512 are a genuinely deep
     * discharged cell (B4): commit them so the four-sample undervoltage
     * latch (scan_voltage / strobe_voltage_low) can fire instead of being
     * silently discarded.  Only implausibly high voltages (code below 240)
     * are rejected here. */
    if (vrefint_raw < 240u)
        return false;

    /* Commit all values together so voltage_ok never publishes a new filtered
     * value with a stale raw code.  Voltage stays in the Vrefint code domain. */
    vrefint_raw_adc = vrefint_raw;
    vrefint_adc = ema_update(vrefint_raw);
    voltage_ok = true;
    raw_temperature_adc = new_raw_temperature_adc;

#if defined(UART_DEBUG) || defined(PRINT_ADC)
    // Расчет температуры по таблице (с коррекцией tc) — только для отладки
    temperature_c = calc_temperature(get_exact_temp_adc());
#endif

#ifdef PRINT_ADC
    // Выводим результат
    EE_PRINTF("%04d, %04d -> Vbat: %ld mV | Temp: %d.%d C\r\n",
              vrefint_adc, raw_temperature_adc, (long)vbat_to_mv_calibrated(),
              temperature_c / 10, temperature_c % 10);
#endif

    return true;
}

/**
 * @brief Полная остановка АЦП для экономии энергии
 *
 * Выполняет:
 *   1. Сброс флага ADON (бит 0 CTLR2) — отключение АЦП
 *   2. Отключение тактирования АЦП (бит 9 APB2PCENR = RCC_ADC1EN)
 *   3. Отключение GPIO аналоговых входов (PD2, PD3 в Hi-Z)
 *
 * После вызова АЦП полностью обесточен. Для повторного использования
 * вызвать adc_init() (требуется повторная калибровка).  Единственная точка
 * вызова — sleep-блок main() перед STANDBY; остальные пути (строб-защита,
 * маяк, пробуждение по кнопке) АЦП не гасят и рассчитывают, что он включён.
 */
void adc_stop(void)
{
    adc_ready = false;
    /* Если АЦП уже отключено (тактирование выключено или ADON=0) — выходим */
    if (!(RCC->APB2PCENR & RCC_ADC1EN) || !(ADC1->CTLR2 & (1 << 0)))
        return;

    /* 1. Отключаем АЦП (ADON = 0) */
    ADC1->CTLR2 &= ~(1 << 0);

    /* 2. Отключаем тактирование ADC1 (бит 9 APB2PCENR) */
    RCC->APB2PCENR &= ~RCC_ADC1EN;

    /* 3. PD2 и PD3 переводим в Analog Input — высокое импедансное состояние (Hi-Z) */
    GPIOD->CFGLR &= ~(0xFF << 8);  /* PD2/PD3: 0b0000 = Analog Input (Hi-Z) */
}

#if defined(UART_DEBUG) || defined(PRINT_ADC)

/**
 * @brief Пересчёт кода Vrefint в милливольты (точно, без libgcc).
 * @param vrefint_adc Код Vrefint (валидный диапазон 256..512).
 * @return Напряжение в мВ = floor(1228800/adc), 0 при adc==0.
 * @details Школьное деление по битам частного (14 итераций). Точно при
 * vrefint_adc >= 129 (частное < 16384); это покрывает и фактический
 * диапазон выборки 256..512, и его возможный калибровочный сдвиг ±22
 * (окно VC_CLIP_* в adc.h).
 * Используется только для отладочного вывода — защита работает
 * непосредственно в кодах АЦП.
 */
__attribute__((noinline)) uint16_t vbat_to_mv(uint16_t vrefint_adc)
{
    uint32_t rem = VREF_NUMERATOR;
    uint16_t q = 0u;

    if (vrefint_adc == 0u)
        return 0u;

    for (int8_t i = 13; i >= 0; i--)
    {
        uint32_t t = (uint32_t)vrefint_adc << i;
        if (rem >= t)
        {
            rem -= t;
            q |= (uint16_t)(1u << i);
        }
    }
    return q;
}

/**
 * @brief Convert the current valid calibrated Vrefint sample to mV.
 * @return Calibrated battery voltage in mV, or 0 without a valid sample.
 */
uint16_t vbat_to_mv_calibrated(void)
{
    if (!voltage_ok)
        return 0u;

    int32_t effective_code = (int32_t)vrefint_adc - (int32_t)OB_CFG->vc;
    /* vbat_to_mv() uses 14 quotient bits; with a valid raw sample and the
     * documented vc range the normal lower bound is 129.  Treat an invalid
     * Option Bytes value or an impossible effective code as no reading. */
    if (effective_code < 129)
        return 0u;

    return vbat_to_mv((uint16_t)effective_code);
}

#endif /* defined(UART_DEBUG) || defined(PRINT_ADC) */

/* ============ Защита по разряду батареи (в кодах Vrefint) ============
 * vbat_mv = floor(1228800/adc); Vrefint растёт при падении напряжения.
 * Все пороги переведены в коды времени компиляции (MV_LT/MV_GE):
 *   vbat < mV  ⟺  adc >= MV_LT(mV)   (низкое напряжение — код высокий)
 *   vbat >= mV ⟺  adc <= MV_GE(mV)
 * Калибровочный vc (int8, коды) входит как e = adc - vc.
 * Смысл индексов (регулирование — EMA-канал, отсечение — raw-канал):
 *   [0] = отсечение 2.70 В на минимальном режиме → down_forever() (спуск по режимам
 *         обязан дойти до CMODE_MIN; аварийный backstop 2.50 В —
 *         вне таблицы, на raw-канале, см. UV_DEEP_* в adc.h)
 *         Порог [0] — на raw-канале: необратимый, не зависит от EMA-лага.
 *   [1..5] = единый подтверждённый каскад всех UI (mode_current):
 *            vbat < swt_cut[mode_current-1] 4 подряд отсчёта ⟺ шаг вниз
 *            (CMODE_MOON..CMODE_MAX; потолок = get_stepi(mode_current))
 *   vbat >= 3100 мВ → без ограничений (CMODE_TURBO / step 511)
 */
static const uint16_t swt_cut[6] =
{   /* vbat < mV ⟺ adc >= это значение */
    MV_LT(2700), MV_LT(2710), MV_LT(2725), MV_LT(2740), MV_LT(2810), MV_LT(3010)
};

/* Counters for the voltage-protection series (scan_voltage).
 * File-scope so reset_voltage_latches() can clear them alongside the latches. */
static uint8_t voff_count = 0;     /* серия снижения режима по напряжению (все UI) */
static uint8_t voff_count_off = 0; /* серия отсечения 2.70 В (минимальный режим) */
static uint8_t vdeep_count = 0;    /* серия backstop 2.50 В (raw) */

/* Код Vrefint, представляющий «критически низкое напряжение» при отсутствии
 * валидной выборки (voltage_ok == false).  Заменяет прежний маркер
 * vbat_mv == 0: все пороги «vbat < mv» срабатывают, «vbat > mv» — нет. */
#define VREF_SENTINEL 1023u

/**
 * @brief Общий пересчёт кода Vrefint: калибровка vc и подмена при
 *        невалидной выборке.
 * @param code Сырой код Vrefint (отфильтрованный или raw).
 * @return (code - vc) при voltage_ok, иначе VREF_SENTINEL - vc
 *         (аналог «критически низкого напряжения» прежнего vbat_mv == 0).
 */
static int32_t vcode_of(uint16_t code)
{
    if (!voltage_ok)
        code = VREF_SENTINEL;
    return (int32_t)code - (int32_t)OB_CFG->vc;
}

/**
 * @brief Калиброванный код Vrefint с учётом vc и валидности выборки.
 * @return (vrefint_adc - vc) при voltage_ok, иначе VREF_SENTINEL - vc.
 */
int32_t adc_eff_vcode(void)
{
    return vcode_of(vrefint_adc);
}

/**
 * @brief Калиброванный СЫРОЙ код Vrefint (без EMA) для аварийного backstop.
 * @return (vrefint_raw_adc - vc) при валидной выборке, иначе VREF_SENTINEL - vc
 *         (тот же fail-safe, что и у adc_eff_vcode()).
 *
 * raw-канал обслуживает оба необратимых порога: аварийный backstop
 * UV_DEEP_VCODE (2.50 В) и штатное отсечение 2.70 В (swt_cut[0]) на
 * минимальном режиме, плюс гарды строба/маяка на AWU-пробуждениях.
 * Необратимый порог не должен зависеть от параметров фильтра и частоты
 * опроса: на 30 Гц EMA отстаёт от raw до 8 кодов (~45 мВ) при медленном
 * монотонном разряде, сдвигая отсечение ниже истинного порога. Выбросы
 * гасятся счётчиками подтверждений (vdeep_count / voff_count_off в
 * scan_voltage()). */
int32_t adc_eff_raw_vcode(void)
{
    return vcode_of(vrefint_raw_adc);
}

/**
 * @brief Обновить флаг низкого заряда маяка по гистерезису 3.10 / 3.20 В.
 *
 * Ниже 3.10 В маяк переходит на двойные вспышки, выше 3.20 В — на одиночные;
 * между порогами состояние не меняется. Обновление выполняется только на
 * валидной выборке (voltage_ok).
 * @return true если флаг beacon_low_voltage изменился.
 */
bool beacon_low_voltage_update(void)
{
    if (!voltage_ok)
        return false;

    bool prev = beacon_low_voltage;
    int32_t eff_vcode = adc_eff_vcode();

    if (eff_vcode >= (int32_t)MV_LT(3100))
        beacon_low_voltage = true;
    else if (eff_vcode <= (int32_t)MV_GE(3200))
        beacon_low_voltage = false;

    return beacon_low_voltage != prev;
}

extern volatile uint8_t need_sleep;

/**
 * @brief Необратимое выключение: обесточить нагрузку и уйти в вечный STANDBY.
 *
 * Защита от глубокого разряда. Сначала обесточивает нагрузку (LED через
 * off_red/off_grn, DAC PD0), затем индицирует состояние одной красной
 * вспышкой 2 с (on_red_h/off_red). Переводит I2C и делитель NTC в Hi-Z,
 * отключает AWU/LSI и все источники пробуждения (кнопка EXTI3, AWU EXTI9
 * и прочие EXTI-линии).
 * Вечный цикл STANDBY: функция не возвращается (в отличие от AWU_Sleep_Now(),
 * который мог вернуться и отменить PDDS).
 */
__attribute__((noinline, noreturn)) void down_forever(void)
{
    /* 0. Сначала обесточить нагрузку: погасить AUX-светодиоды через штатные
     *    ф-ции (уважают особенность PC6/PC7) и отключить питание DAC (PD0),
     *    чтобы основной диод не светил во время индикационной вспышки и не
     *    сажал разряженный АКБ. */
    off_red();
    off_grn();
#if USE_IND_RGB
    off_blue();
#endif
    dac_pwrpin_off();

    /* 1. Индикация критического разряда: одна красная вспышка 2 с.
     *    Блокирующе (busy-wait). По окончании безусловно гасим красный (off_red):
     *    menu_entry_flash() звал smart_off_leds(), который при включённой
     *    подсветке (EE.aux) зажигал on_red_l() (слабый красный), и в STANDBY
     *    CH32V003 сохраняет подтяжку GPIO — диод продолжал тлеть до нуля. */
    on_red_h();
    wait_ms(2000);
    off_red();
 
    /* 2. I2C-линии PC1/PC2, кнопка PC3 (отключение pull-up для предотвращения
     *    утечки при зажатой кнопке на разряженном АКБ) и делитель NTC PD2/PD3 → Hi-Z Analog. */
    GPIOC->OUTDR &= ~(1 << 3);
    GPIOC->CFGLR &= ~((0x0F << 4) | (0x0F << 8) | (0x0F << 12));
    GPIOD->CFGLR &= ~((0xFFUL << 8) | (0xFUL << 24)); /* PD2/PD3/PD6 */

    /* 3. Остановить AWU и LSI — не потребляют ток в STANDBY и не дают
     *    события пробуждения (EXTI Line9). */
    PWR->AWUCSR &= ~PWR_AWUCSR_AWUEN;
    RCC->RSTSCKR &= ~RCC_LSION;

    /* 4. Замаскировать ВСЕ EXTI-прерывания и события: ни кнопка (Line3),
     *    ни AWU (Line9) не смогут разбудить MCU из STANDBY. Очистка
     *    триггеров и pending-флагов — чтобы нажатие во время входа
     *    в сон не сформировало отложенное событие. */
    EXTI->INTENR = 0;
    EXTI->EVENR  = 0;
    EXTI->RTENR  = 0;
    EXTI->FTENR  = 0;
    /* INTFR — rc_w1: pending-флаги сбрасываются записью ЕДИНИЦ (линии
     * 0..8 у CH32V003). Прежняя запись 0 не очищала ничего и оставляла
     * отложенное пробуждение после снятия масок. */
    EXTI->INTFR  = 0x1FFu;

    /* 5. Снять IRQ EXTI7_0 (кнопка), AWU и TIM2 из NVIC — страховка на
     *    случай теоретического пробуждения: обработчики не выполнятся. */
    NVIC->IRER[0] = (1 << 20) | (1 << 21);
    NVIC->IRER[1] = (1 << (38 & 0x1F));

    /* 6. Вечный STANDBY: AWU_Sleep_Now() содержит тяжёлую последовательность
     *    __WFI() (WCH: PDDS+SLEEPDEEP+WFE) — она уже слинкована и используется
     *    main loop, поэтому здесь её не инлайним, а вызываем. Если каким-то
     *    образом WFI вернулся (все EXTI замаскированы — вернуться не может),
     *    цикл снова уходит в STANDBY. Управление не возвращается.
     *    wakeup_source сбрасываем здесь: нажатие во время индикационной
     *    вспышки (EXTI3 ещё активна) иначе заставило бы AWU_Sleep_Now()
     *    пропустить WFI и зациклить MCU на полных 24 МГЦ. */
    wakeup_source = WS_NONE;
    iap_requested = 0;
    for (;;)
    {
        AWU_Sleep_Now();
    }
}

/**
 * @brief Battery undervoltage protection (call at 30 Hz), в кодах Vrefint.
 *
 * Двухуровневая защита разряда; регулирование — единый EMA-канал
 * (adc_eff_vcode), необратимые пороги — на raw-канале (adc_eff_raw_vcode):
 *   1. Backstop глубокого разряда < 2.50 В (raw, UV_DEEP_*): работает на
 *      любой яркости, пока постепенный спуск не дошёл до минимального режима,
 *      а АКБ проваливается быстрее каскада. Без раннего return — каскад/потолок
 *      продолжают считаться, отскок после шага вниз сбрасывает серию.
 *   2. Отсечение 2.70 В (raw, swt_cut[0]) — на минимальном режиме
 *      (единый каскад всех UI завершён на CMODE_MIN): порог
 *      соответствует ТЗ «спуск по режимам до минимального,
 *      выключение при 2.70 В». Как и backstop, необратимый порог не должен
 *      зависеть от параметров фильтра и частоты опроса: на 30 Гц EMA отстаёт
 *      от raw до 8 кодов (~45 мВ) при медленном монотонном разряде (EAUX/
 *      бодрствование делают этот путь постоянным), что сдвигает отсечение
 *      на ~2.65 В. Гейт at_min задаётся состоянием каскада, а не каналом —
 *      гонки raw/EMA на последнем шаге спуска нет.
 *
 * Единый подтверждённый каскад для ВСЕХ UI: при 4 подряд отсчётах ниже
 * swt_cut[mode_current-1] (UNDERVOLT_CONFIRM_COUNT) mode_current уходит
 * на ступень вниз с сигналом aux_err() (ERRO_RED, гейт UIF_EAUX_ONOFF);
 * потолок яркости — get_stepi(mode_current): для UI2/UI3 это сам режим,
 * для UI1 (ramping) и тактического — кламп step_user (плавный SS_SLOW).
 * Переход «min → off» принадлежит отсечению 2.70 В (п. 2 выше).
 * volt_stop_mode и mode_current убывают в течение просадки и НЕ
 * восстанавливаются при росте напряжения (ТЗ: монотонный латч) —
 * сброс в CMODE_TURBO только при выкл/вкл (off_driver).
 *
 * Все сравнения выполняются над кодом Vrefint (без делений); калибровочный
 * vc учитывается как сдвиг кода.  При voltage_ok == false (таймаут/сбой
 * АЦП) потолок яркости и ступенчатое снижение режима не пересчитываются,
 * все серии подтверждений рвутся: сохраняется последний достоверный
 * потолок, чтобы sentinel-код не воспринимался как реальное напряжение.
 * Отсечение и backstop на невалидной выборке НЕ выполняются; безопасность
 * при затяжном сбое обеспечивает scan_limiters_fault() (гашение луча).
 */
/**
 * @brief Сбросить серии подтверждений защиты по напряжению.
 *
 * Сбой/таймаут АЦП рвёт серии подтверждений, но сохраняет текущий
 * защитный потолок volt_stop_mode.
 */
static void reset_voltage_streaks(void)
{
    voff_count = 0;
    voff_count_off = 0;
    vdeep_count = 0;
}

/**
 * @brief Сбросить все латчи потолка режимов и серии подтверждений.
 *
 * Вызывается при неактивном драйвере (выкл/вкл фонаря): монотонный латч
 * volt_stop_mode возвращается в CMODE_TURBO, все счётчики серий обнуляются.
 */
void reset_voltage_latches(void)
{
    reset_voltage_streaks();
    volt_stop_mode = CMODE_TURBO;
}

void scan_voltage(void)
{
    int32_t eff_vcode = adc_eff_vcode();
    int32_t deep_vcode = adc_eff_raw_vcode();

    /* Сбой/таймаут АЦП даёт sentinel-код, а не измерение.  Пересчёт потолка,
     * снижение режима и индикация выполняются только по валидной выборке:
     * иначе sentinel уводил UI2 в режим 0 с защёлкой volt_stop_mode до
     * перезагрузки (потухший луч + ложные ERRO_RED/VWARNING).  При затяжном
     * сбое луч гасит scan_limiters_fault(). */
    if (!voltage_ok)
    {
        /* Сбой — не отсчёт: невалидная выборка рвёт ВСЕ серии подтверждений
         * (UNDERVOLT_CONFIRM_COUNT / UV_DEEP_CONFIRM), как это делает и
         * low_count в strobe_voltage_low(). Текущий потолок volt_stop_mode
         * сохраняется. */
        reset_voltage_streaks();
        return;
    }

    /* Гистерезис низкого заряда маяка: < 3.10 В / >= 3.20 В */
    (void)beacon_low_voltage_update();

    if (!driver_is_active())
    {
        /* Серии не переживают период неактивности: иначе накопленные
         * подтверждения «доигрывались» бы на реактивации. */
        reset_voltage_latches();
        return;
    }

    /* 1. Аварийный backstop глубокого разряда (< 2.50 В) на любой яркости.
     * raw-канал: необратимый аварийный порог не должен зависеть от
     * параметров EMA и частоты опроса (в термо-сне лаг EMA до ~64 с).
     * Без раннего return: каскад/потолок ниже продолжают работать, отскок
     * напряжения после шага вниз сбрасывает серию; down_forever() — только
     * если АКБ держится ниже 2.50 В под нагрузкой дольше UV_DEEP_CONFIRM
     * подтверждений подряд. Штатный путь завершения спуска — отсечение
     * 2.70 В на минимальном режиме (блок 3 ниже): во всех достижимых точках оно
     * срабатывает раньше (2.70 В против 2.50 В — оба на raw-канале, 4 против 8
     * подтверждений). Выборка здесь гарантированно валидна (ранний return
     * выше): таймаут/сбой АЦП давал бы код-сентинел и ложно трактовался
     * как разряд. Реально низкие коды (>512, vbat < 2.4 В) валидны (B4) и
     * входят в порог наравне с 2.4..2.5 В. Безопасность при сбое АЦП
     * обеспечивает scan_limiters_fault() (термо-фейл -> гашение луча). */
    if (deep_vcode >= (int32_t)UV_DEEP_VCODE)
    {
        if (++vdeep_count > UV_DEEP_CONFIRM)
        {
            vdeep_count = 0;
            down_forever();
        }
    }
    else
    {
        vdeep_count = 0;
    }

#if USE_EX_AUX
    exaux(eff_vcode);
#endif

    /* 2. Подтверждённый каскад снижения режима по напряжению — для ВСЕХ UI.
     * mode_current — эффективный режим каскада (CMODE_TURBO на включении,
     * дискретные UI2/UI3 управляют им напрямую); потолок яркости —
     * get_stepi(mode_current), монотонно не возрастает до выкл/вкл
     * (off_driver сбрасывает в CMODE_TURBO, латчи — reset_voltage_latches).
     * Снижение — на 4-м подряд отсчёте ниже swt_cut[mode_current-1]
     * (UNDERVOLT_CONFIRM_COUNT); невалидная выборка, отскок напряжения
     * и неактивный драйвер рвут серию. Работает только ВЫШЕ минимального
     * режима: переход «минимум → выкл» принадлежит отсечению 2.70 В
     * (блок 3 ниже).
     * Шаг вниз здесь только декрементирует состояние — яркость НЕ
     * переписывается (применение — клампы ниже, на первом скане, когда
     * гейт каскада отпустит). Безусловный set_current(get_stepi(...))
     * корректен лишь для UI2/UI3 (mode_current == яркость); в UI1 и
     * тактическом mode_current — потолок-латч от CMODE_TURBO, и установка
     * поднимала бы яркость пользователя до нового потолка при каждом
     * пороге, ниже которого пользователь был сам (рост яркости при
     * разряде АКБ — регрессия 627d4bc). */
    if (mode_current > CMODE_MIN &&
        (eff_vcode >= (int32_t)swt_cut[mode_current - 1]))
    {
        if (++voff_count > UNDERVOLT_CONFIRM_COUNT)
        {
            voff_count = 0;
            --mode_current;
            if (volt_stop_mode > mode_current)
                volt_stop_mode = mode_current;
            aux_err_now();       // сигнализируем о сбросе
        }
        return;
    }

    voff_count = 0;

    /* Кламп яркости к потолку каскада — единственная точка применения
     * шага вниз (выше — только --mode_current). Все UI: ui_table_idx
     * клампится к 1..3 вне boot-меню. UI2/UI3: step_user == modes[режим
     * до шага] > новый потолок, кламп воспроизводит безусловный
     * set_current прежнего каскада (одним сканом позже — гейт каскада
     * выше держит early-return, пока напряжение ниже нового порога или
     * каскад не дошёл до CMODE_MIN). */
    uint8_t ui_index = ui_table_idx;
    uint16_t v_max = get_stepi(mode_current);

    if (ui_index == 1)
    {
        /* UI1: max_step — потолок рампинга с термочастью limiter.
         * При удержании рампинг упирается в потолок (плавный ретаргет
         * SS_SLOW); после отпускания цель — потолок целиком: requested
         * brightness в step_user остаётся прерогативой термолимитера
         * (get_step_tc). */
        max_step = (v_max > limiter) ? (uint16_t)(v_max - limiter) : 1u;
        uint16_t target = Pressed ? max_step : v_max;
        if (step_user > target)
            set_current(target, SS_SLOW);
    }
    else if (step_user > v_max)
    {
        /* UI2/UI3: применение шага каскада (см. выше). Тактический UI:
         * кламп к потолку (моментарка пересетит яркость при каждом
         * нажатии — кламп держит её в рамках на время удержания). */
        set_current(v_max, SS_SLOW);
    }

    /* 3. Отсечение 2.70 В (raw-канал) — когда постепенный спуск дошёл
     * до минимального режима (каскад завершён на CMODE_MIN). Единый гейт
     * для всех UI: состояние каскада mode_current, а не канал измерения —
     * гонки raw/EMA нет. Порог соответствует ТЗ «выключение при 2.70 В». */
    bool at_min = (mode_current <= CMODE_MIN);

    if (at_min && (deep_vcode >= (int32_t)swt_cut[0]))
    {
        if (++voff_count_off > UNDERVOLT_CONFIRM_COUNT)
        {
            voff_count_off = 0;
            down_forever();
        }
    }
    else
    {
        voff_count_off = 0;
    }
}

/**
 * @brief Battery-only protection for the strobe driver (no DAC writes).
 *
 * The strobe FSM owns the DAC waveform, so scan_voltage() deliberately
 * bypasses MODE_STROB and the 2.7 V deep-discharge latch never runs while
 * a strobe is active.  This guard restores only the battery half of that
 * safety net: it takes a read-only NTC/Vrefint sample and, after four
 * consecutive valid sub-2.7 V readings (including the deep-discharge
 * codes above 512, vbat < 2.4 V), tells the caller to abort the strobe.
 * It never touches the DAC, so the pulse shape is unaffected.
 *
 * The ADC is left running: it is powered down only by the main-loop sleep
 * block, immediately before STANDBY.  Stopping it here would break the awake
 * path — the strobe can be stopped by a button hold while the MCU stays
 * awake, and the following sample_and_scan() would read a powered-down ADC
 * (sentinel -> mode cascade to 0 / latched volt_stop_mode).  The extra
 * quiescent current of a clocked ADC during the short awake windows is
 * accepted; powering it down again would re-create that failure unless
 * adc_read() gained its own re-init guard.
 *
 * @return true when the strobe must be stopped (deep discharge).
 */
#if USE_STROBE_ADC_GUARD
/**
 * @brief Combined strobe battery/measurement state (USE_STROBE_ADC_GUARD).
 *
 * Same single read-only sample as strobe_voltage_low(), plus a separate
 * streak counter for acquisition failures: 3 failed adc_read() in a row
 * report STROBE_ADC_DEAD so the caller stops the strobe recoverably —
 * a dead measurement is NOT proof of deep discharge and must not reach
 * down_forever().  Any valid sample clears the failure streak; firing
 * either threshold clears its own counter, so a fresh strobe start begins
 * a new series.  The undervoltage latch (low_count, four consecutive
 * valid sub-2.7 V readings including codes above 512) behaves exactly
 * like strobe_voltage_low().
 *
 * @return STROBE_BATT_OK, STROBE_BATT_LOW or STROBE_ADC_DEAD.
 */
uint8_t strobe_battery_state(void)
{
    static uint8_t low_count = 0;
    static uint8_t fail_streak = 0;

    adc_init();
    bool ok = adc_read();

    if (!ok)
    {
        /* Сбой измерения — не отсчёт разряда: рвёт серию низких выборок
         * (как недостижение порога в обычной логике) и копит свою серию. */
        low_count = 0;
        if (++fail_streak >= STROBE_ADC_FAIL_CONFIRM)
        {
            fail_streak = 0;
            return STROBE_ADC_DEAD;
        }
        return STROBE_BATT_OK;
    }
    fail_streak = 0;

    if (adc_eff_raw_vcode() >= (int32_t)swt_cut[0])
    {
        if (++low_count > UNDERVOLT_CONFIRM_COUNT)
        {
            low_count = 0;
            return STROBE_BATT_LOW;
        }
    }
    else
    {
        low_count = 0;
    }

    return STROBE_BATT_OK;
}
#else
bool strobe_voltage_low(void)
{
    static uint8_t low_count = 0;

    adc_init();
    bool ok = adc_read();

    if (ok && (adc_eff_raw_vcode() >= (int32_t)swt_cut[0]))
    {
        if (++low_count > UNDERVOLT_CONFIRM_COUNT)
        {
            low_count = 0;
            return true;
        }
    }
    else
    {
        low_count = 0;
    }

    return false;
}
#endif /* USE_STROBE_ADC_GUARD */

/** @brief Get battery indicator flash count (0-6) based on Vbat (в кодах Vrefint).
 *
 * Делает свежий замер АЦП, чтобы индикация отражала текущий заряд АКБ, а не
 * устаревшее значение EMA-фильтра. Тот хранит последнее измерение под
 * нагрузкой и не успевает отреагировать на восстановление напряжения после
 * выключения фонаря — сразу после выключения индикация показывала
 * заниженный уровень (3 вспышки вместо 5). Сырой код (adc_eff_raw_vcode) —
 * мгновенное значение без лага фильтра; пороги разбиты на 200 мВ, так что
 * шум выборки не перебивает счёт. При сбое замера (АЦП обесточен во сне /
 * таймаут) используется заранее взятый EMA-как резерв, а не sentinel
 * «критически низкого напряжения». */
uint8_t bat_get_flashes(void) {
	static const uint16_t thresholds[] = {MV_LT(3000), MV_LT(3200), MV_LT(3400),
	                                      MV_LT(3600), MV_LT(3800), MV_LT(4000)};
	/* EMA-значение — резерв на случай неудачного свежего замера (снимается
	 * до adc_read(), чтобы сбой не заставлял падать на sentinel). */
	int32_t eff_vcode = adc_eff_vcode();
	if (adc_read())
		eff_vcode = adc_eff_raw_vcode();
	for (uint8_t i = 0; i < sizeof(thresholds) / sizeof(thresholds[0]); i++) {
		if (eff_vcode >= (int32_t)thresholds[i]) return i;
	}
	return 6;
}
