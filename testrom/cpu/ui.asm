.segment "CODE"

.macro TEXT_AT column, row, label
    lda #(((row) * 32 + (column)) * 2)
    jsr TextSetCursor
    ldx #label
    jsr TextPrint
.endmacro

MenuPrevious:
    lda menu_index
    beq @wrap
    dec menu_index
    jmp EnsureMenuVisible
@wrap:
    lda #TEST_COUNT - 1
    sta menu_index
    jmp EnsureMenuVisible

MenuNext:
    inc menu_index
    lda menu_index
    cmp #TEST_COUNT
    bcc @done
    stz menu_index
@done:
    jmp EnsureMenuVisible

EnsureMenuVisible:
    lda menu_index
    cmp menu_top
    bcs @check_bottom
    sta menu_top
    rts
@check_bottom:
    sec
    sbc menu_top
    cmp #17
    bcc @done
    lda menu_index
    sec
    sbc #16
    sta menu_top
@done:
    rts

RenderMenu:
    jsr BackgroundSetNormal
    jsr TextClearMap
    TEXT_AT 1, 1, StrTitle
    TEXT_AT 1, 3, StrMenuHelpA
    TEXT_AT 16, 3, StrMenuHelpStart

    lda menu_top
    sta ui_index
    lda #((5 * 32 + 1) * 2)
    sta ui_line
@loop:
    lda ui_line
    jsr TextSetCursor
    lda ui_index
    cmp menu_index
    bne @not_selected
    lda #'>'
    bra @marker
@not_selected:
    lda #' '
@marker:
    jsr TextPutChar

    lda ui_line
    clc
    adc #$0004
    jsr TextSetCursor
    lda ui_index
    asl
    asl
    asl
    asl
    tay
    ldx TestRegistry+TD_NAME,y
    jsr TextPrint

    lda ui_line
    clc
    adc #$0040
    sta ui_line
    inc ui_index
    lda ui_index
    cmp #TEST_COUNT
    bcs @menu_done
    lda ui_line
    cmp #((22 * 32 + 1) * 2)
    bcc @loop

@menu_done:
    TEXT_AT 1, 22, StrASelect
    TEXT_AT 1, 23, StrStartAll
    TEXT_AT 1, 24, StrColdHelp
    rts

RenderRunning:
    jsr BackgroundSetNormal
    jsr PpuHideVisual
    jsr TextClearMap
    TEXT_AT 1, 1, StrTitle
    TEXT_AT 1, 4, StrRunning
    lda current_test
    asl
    asl
    asl
    asl
    tay
    lda #((6 * 32 + 1) * 2)
    jsr TextSetCursor
    ldx TestRegistry+TD_NAME,y
    jsr TextPrint
    rts

RenderResult:
    jsr BackgroundSetForResult
    jsr TextClearMap
    TEXT_AT 1, 1, StrTitle
    lda #((4 * 32 + 1) * 2)
    jsr TextSetCursor
    ldy current_desc
    ldx TestRegistry+TD_NAME,y
    jsr TextPrint

    TEXT_AT 1, 7, StrResult
    lda test_result
    cmp #TEST_RESULT_PASS
    beq @pass
    cmp #TEST_RESULT_TIMEOUT
    beq @timeout
    cmp #TEST_RESULT_SKIPPED
    beq @skipped
    cmp #TEST_RESULT_REBOOT_REQUIRED
    beq @reboot
    cmp #TEST_RESULT_STOPPED
    beq @stopped
    ldx #StrFail
    bra @print_result
@pass:
    ldx #StrPass
    bra @print_result
@timeout:
    ldx #StrTimeout
    bra @print_result
@skipped:
    ldx #StrSkipped
    bra @print_result
@reboot:
    ldx #StrReboot
    bra @print_result
@stopped:
    ldx #StrStopped
@print_result:
    lda #((7 * 32 + 10) * 2)
    jsr TextSetCursor
    jsr TextPrint

    lda test_result
    cmp #TEST_RESULT_SKIPPED
    bne :+
    jmp @footer
:
    cmp #TEST_RESULT_REBOOT_REQUIRED
    bne :+
    jmp @footer
:
    cmp #TEST_RESULT_STOPPED
    bne :+
    jmp @footer
:
    cmp #TEST_RESULT_PASS
    bne @details
    ldy current_desc
    sep #$20
    .a8
    lda TestRegistry+TD_VALIDATOR,y
    cmp #VALIDATE_SAVE_RESTORE
    beq @save_pass
    cmp #VALIDATE_SAVE_COMMIT
    beq @save_pass
    rep #$20
    .a16
    bra @footer
@save_pass:
    rep #$20
    .a16
    TEXT_AT 1, 10, StrSaveToken
    lda $700302
    jsr TextPrintHex16
    TEXT_AT 1, 12, StrTokenCheck
    bra @footer
@details:
    TEXT_AT 1, 10, StrExpected
    lda last_expected
    jsr TextPrintHex16
    TEXT_AT 1, 11, StrActual
    lda last_actual
    jsr TextPrintHex16
    TEXT_AT 1, 12, StrAddress
    lda last_address
    jsr TextPrintHex16

@footer:
    lda pio_active
    beq :+
    jsr RenderPioStats
:
    TEXT_AT 1, 22, StrARunAgain
    TEXT_AT 1, 23, StrBBack
    rts

UpdateResultVisual:
    rep #$20
    .a16
    lda test_result
    cmp #TEST_RESULT_TIMEOUT
    beq @hide

    sep #$20
    .a8
    lda current_flags
    and #TEST_FLAG_VISUAL
    beq @hide8
    rep #$20
    .a16
    jmp PpuShowCurrentVisual
@hide8:
    rep #$20
    .a16
@hide:
    jmp PpuHideVisual

ResultScreen:
    jsr UpdateResultVisual
    jsr RenderResult
@loop:
    jsr WaitFrame
    jsr PpuUploadTextMap
    jsr InputPoll
    lda joy_pressed
    bit #JOY_B
    bne @done
    bit #JOY_A
    beq @loop

    jsr RenderRunning
    jsr WaitFrame
    jsr PpuUploadTextMap
    jsr RunCurrentTest
    jsr UpdateResultVisual
    jsr RenderResult
    bra @loop
@done:
    rts

RunAllTests:
    stz pass_count
    stz fail_count
    stz timeout_total
    stz skip_count
    lda #$FFFF
    sta first_failure
    sta first_pio_bank
    stz ui_index

@next:
    lda ui_index
    asl
    asl
    asl
    asl
    tay
    sep #$20
    .a8
    lda TestRegistry+TD_FLAGS,y
    and #TEST_FLAG_MANUAL
    beq :+
    jmp @skip_manual
:
    rep #$20
    .a16
    lda ui_index
    sta current_test
    jsr RenderRunning
    jsr WaitFrame
    jsr PpuUploadTextMap
    jsr RunCurrentTest

    lda test_result
    cmp #TEST_RESULT_PASS
    beq @passed
    cmp #TEST_RESULT_TIMEOUT
    beq @timed_out
    cmp #TEST_RESULT_SKIPPED
    beq @skipped
    inc fail_count
    bra @record_failure
@timed_out:
    inc timeout_total
@record_failure:
    lda first_failure
    cmp #$FFFF
    bne @advance
    lda ui_index
    sta first_failure
    lda last_expected
    sta first_expected
    lda last_actual
    sta first_actual
    lda last_address
    sta first_address
    lda pio_active
    beq @advance
    lda pio_fail_bank
    sta first_pio_bank
    bra @advance
@passed:
    inc pass_count
    bra @advance
@skipped:
    lda current_flags
    bit #TEST_FLAG_OPTIONAL
    bne :+
    inc fail_count
    bra @record_failure
:
    inc skip_count
@advance:
    rep #$20
    .a16
@skip_manual:
    rep #$20
    .a16
    inc ui_index
    lda ui_index
    cmp #TEST_COUNT
    bcs :+
    jmp @next
:
    rts

RenderSummary:
    jsr BackgroundSetForSummary
    jsr PpuHideVisual
    jsr TextClearMap
    TEXT_AT 1, 1, StrTitle
    TEXT_AT 1, 4, StrRunAll

    TEXT_AT 1, 7, StrPassCount
    lda pass_count
    jsr TextPrintHex16
    TEXT_AT 1, 8, StrFailCount
    lda fail_count
    jsr TextPrintHex16
    TEXT_AT 1, 9, StrTimeoutCount
    lda timeout_total
    jsr TextPrintHex16

    TEXT_AT 1, 10, StrSkipCount
    lda skip_count
    jsr TextPrintHex16

    lda first_failure
    cmp #$FFFF
    bne :+
    jmp @all_passed
:
    TEXT_AT 1, 12, StrLastFailure
    lda first_failure
    asl
    asl
    asl
    asl
    tay
    lda #((14 * 32 + 1) * 2)
    jsr TextSetCursor
    ldx TestRegistry+TD_NAME,y
    jsr TextPrint
    TEXT_AT 1, 16, StrExpected
    lda first_expected
    jsr TextPrintHex16
    TEXT_AT 1, 17, StrActual
    lda first_actual
    jsr TextPrintHex16
    TEXT_AT 1, 18, StrAddress
    lda first_address
    jsr TextPrintHex16
    lda first_pio_bank
    cmp #$FFFF
    beq @footer
    TEXT_AT 1, 19, StrPioBank
    lda first_pio_bank
    jsr TextPrintHex16
    bra @footer
@all_passed:
    TEXT_AT 1, 12, StrAllPassed
    TEXT_AT 1, 14, StrSaveToken
    lda save_token
    jsr TextPrintHex16
    TEXT_AT 1, 16, StrColdNeeded
@footer:
    TEXT_AT 1, 23, StrBBack
    rts

SummaryScreen:
    jsr RenderSummary
@loop:
    jsr WaitFrame
    jsr PpuUploadTextMap
    jsr InputPoll
    lda joy_pressed
    bit #JOY_B
    beq @loop
    rts
