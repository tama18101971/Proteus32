ENTRY( _start )

__stack_size = 512;

PROVIDE( _stack_size = __stack_size );

MEMORY
{
    FLASH (rx) : ORIGIN = 0x0, LENGTH = FLASH_SIZE
    RAM (xrw) : ORIGIN = 0x20000000, LENGTH = RAM_SIZE
}

SECTIONS
{
    .init :
    {
        _sinit = .;
        . = ALIGN(4);
        KEEP(*(SORT_NONE(.init)))
        . = ALIGN(4);
        _einit = .;
    } >FLASH AT>FLASH

    .vector :
    {
        *(.vector);
        . = ALIGN(4);
    } >FLASH AT>FLASH

    .highcode_initlalign :
    {
        . = ALIGN(4);
        PROVIDE(_highcode_init_lma = .);
    } >FLASH AT>FLASH

    .highcode_init :
    {
        PROVIDE(_highcode_init_vma_start = .);
        . = ALIGN(1024);
        *(.vector)
        KEEP(*(SORT_NONE(.vector_handler)))
        *(.highcode_init)
        *(.highcode_init.*)
        . = ALIGN(4);
        PROVIDE(_highcode_init_vma_end = .);
    } >RAM AT>FLASH

    .highcodelalign :
    {
        . = ALIGN(4);
        PROVIDE(_highcode_lma = .);
    } >FLASH AT>FLASH

    .highcode :
    {
        . = ALIGN(4);
        PROVIDE(_highcode_vma_start = .);
        *(.highcode)
        *(.highcode.*)
        *(.highcode_lp)
        *(.highcode_lp.*)
        . = ALIGN(4);
        PROVIDE(_highcode_vma_end = .);
    } >RAM AT>FLASH

    .text :
    {
        . = ALIGN(4);
        /* Low Flash addresses let the linker shorten references to tables. */
        *(.rodata*)
        *(.text)
        /* Keep direct calls within RVC reach where possible. This order came
         * from the Flash audit and was tested at 50ae0bf with WCH GCC 12.2.
         * The final wildcard picks up new sections and renamed LTO clones. */
        *(.text.handle_reset)
        *(.text.wl_commit_if_dirty)
        *(.text.wl_hal_ob_program.constprop.0)
        *(.text.wl_ob_init)
        *(.text.i2c_init.constprop.0.isra.0)
        *(.text.wl_wait_idle)
        *(.text.wl_crc)
        *(.text.start_aux_beacon)
        *(.text.AWU_IRQHandler)
        *(.text.wl_took_error)
        *(.text.HardFault_Handler)
        *(.text.AWU_init)
        *(.text.wl_hal_is_erased)
        *(.text.wl_locate)
        *(.text.wl_cursor_next)
        *(.text.SystemInit)
        *(.text.wl_ob_write)
        *(.text.wl_hal_read)
        *(.text.adc_init)
        *(.text.is_aux_mode)
        *(.text.wake_i2c)
        *(.text.adc_eff_raw_vcode)
        *(.text.startup.main)
        *(.text.sample_and_scan)
        *(.text.dac_set_voltage.isra.0)
        *(.text.emit_event)
        *(.text.i2c_fail_stop)
        *(.text.slot_batt_ind)
        *(.text.memcmp)
        *(.text.scan_limiters)
        *(.text.driver_is_active)
        *(.text.thermal_sleep_allowed)
        *(.text.set_current_ll)
        *(.text.out_set_stc)
        *(.text.adc_read)
        *(.text.i2c_wait_flag)
        *(.text.scan_limiters_fault)
        *(.text.adc_eff_vcode)
        *(.text.scan_voltage)
        *(.text.on_red_h)
        *(.text.AWU_Sleep_Now)
        *(.text.handle_aux_cmd.constprop.0)
        *(.text.tim2_start)
        *(.text.down_forever)
        *(.text.lock_light_off)
        *(.text.on_turbo_ui1)
        *(.text.EXTI7_0_IRQHandler)
        *(.text.beacon_low_voltage_update)
        *(.text.menu_entry_flash)
        *(.text.SetBrightness)
        *(.text.menu_exit)
        *(.text.smart_off_leds)
        *(.text.set_current)
        *(.text.get_up_mode)
        *(.text.on_xmode_ui2)
        *(.text.slot_block_beacon)
        *(.text.mode_up_ui2)
        *(.text.menu_wait_release)
        *(.text.off_driver)
        *(.text.wait_ms)
        *(.text.reset_limiters)
        *(.text.get_step_tc)
        *(.text.save_def_ui1)
        *(.text.get_stepi)
        *(.text.on_mode_clamped)
        *(.text.save_def_ui2)
        *(.text.off_red)
        *(.text.ee_defaults)
        *(.text.on_driver)
        *(.text.stop_aux_if.lto_priv.0)
        *(.text.on_mode)
        *(.text.on_turbo_ui2)
        *(.text.off_strobe)
        *(.text.on_rumpdown_ui1)
        *(.text.on_xmode_ui1)
        *(.text.slot_eauxmode)
        *(.text.enter_eaux_mode)
        *(.text.aux_err_now)
        *(.text.slot_ipsmode)
        *(.text.blink_light)
        *(.text.slot_tactical)
        *(.text.aux_magic_cue)
        *(.text.get_mode_down_ui2)
        *(.text.aux_on)
        *(.text.step_down_ui2)
        *(.text.start_aux_cmd)
        *(.text.step_down_ui1)
        *(.text.ON_POWER)
        *(.text.slot_memory)
        *(.text.set_curri)
        *(.text.enter_magic_mode)
        *(.text.aux_refresh_backlight)
        *(.text.off_aux_cmd)
        *(.text.slot_block)
        *(.text.off_driver_false)
        *(.text.vector_handler)
        *(.text.reset2def)
        *(.text.on_moon_ui2)
        *(.text.on_rumpup_ui1)
        *(.text.aux_off)
        *(.text.exit_magic_mode)
        *(.text.off_auto_repeat)
        *(.text.clr_indicator)
        *(.text.OFF_POWER)
        *(.text.slot_toggle_ack)
        *(.text.enter_bm_mode)
        *(.text.slot_ui_select)
        *(.text.enter_chtk_mode)
        *(.text.save_def_blink)
        *(.text.up_strobe)
        *(.text.slot_beacon)
        *(.text.aux_needs_dac)
        *(.text.block_ack)
        *(.text.enter_bl_mode)
        *(.text.on_min_ui2)
        *(.text.start_aux_strobe)
        *(.text.TIM2_IRQHandler)
        *(.text.enter_lm_en_mode)
        *(.text.slot_backlight)
        *(.text.unblock_drv)
        *(.text.start_aux_array)
        *(.text.enter_bt_mode)
        *(.text.slot_strobe)
        *(.text.start_aux_cmd.part.0)
        *(.text.enter_ml_mode)
        *(.text.enter_lm_time_mode)
        *(.text.aux_count)
        *(.text.ui_invalid_selection)
        *(.text.handle_aux.isra.0)
        *(.text.enter_uis_mode)
        *(.text.slot_empty)
        *(.text.calibration)
        *(.text.mode_down_ui2)
        *(.text.ui_table_lookup.isra.0)
        *(.text.handle_aux_array.constprop.0)
        *(.text.slot_get.lto_priv.0)
        *(.text.*)
        *(.gnu.linkonce.t.*)
        . = ALIGN(4);
    } >FLASH AT>FLASH

    .fini :
    {
        KEEP(*(SORT_NONE(.fini)))
        . = ALIGN(4);
    } >FLASH AT>FLASH

    PROVIDE( _etext = . );
    PROVIDE( _eitcm = . );

    .dalign :
    {
        . = ALIGN(4);
        PROVIDE(_data_vma = .);
    } >RAM AT>FLASH

    .dlalign :
    {
        . = ALIGN(4);
        PROVIDE(_data_lma = .);
    } >FLASH AT>FLASH

    .data :
    {
        *(.gnu.linkonce.r.*)
        *(.data .data.*)
        *(.gnu.linkonce.d.*)
        . = ALIGN(4);
        PROVIDE( __global_pointer$ = . + 0x800 );
        *(.sdata .sdata.*)
        *(.sdata2.*)
        *(.gnu.linkonce.s.*)
        . = ALIGN(4);
        *(.srodata.cst16)
        *(.srodata.cst8)
        *(.srodata.cst4)
        *(.srodata.cst2)
        *(.srodata .srodata.*)
        . = ALIGN(4);
        PROVIDE( _edata = .);
    } >RAM AT>FLASH

    .bss :
    {
        . = ALIGN(4);
        PROVIDE( _sbss = .);
        *(SORT_BY_ALIGNMENT(.sbss*))
        *(.gnu.linkonce.sb.*)
        *(SORT_BY_ALIGNMENT(.bss*))
        *(.gnu.linkonce.b.*)
        *(COMMON*)
        . = ALIGN(4);
        PROVIDE( _ebss = .);
    } >RAM AT>FLASH

    PROVIDE( _end = _ebss);
    PROVIDE( end = . );

    .stack ORIGIN(RAM) + LENGTH(RAM) - __stack_size :
    {
        PROVIDE( _heap_end = . );
        . = ALIGN(4);
        PROVIDE(_susrstack = . );
        . = . + __stack_size;
        PROVIDE( _eusrstack = .);
        __freertos_irq_stack_top = .;
    } >RAM

    ASSERT(_ebss <= ORIGIN(RAM) + LENGTH(RAM) - __stack_size, "RAM overflow into stack")
}
