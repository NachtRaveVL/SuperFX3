.segment "CODE"

; One block fits wholly within either cartridge bank and one WRAM-port DMA.
PIO_BLOCK_BYTES = $4000
PIO_BLOCK_KIB = 16
PIO_CPU = 0
PIO_DMA_READ = 1
PIO_DMA_WRITE = 2
PIO_TURNAROUND = 3
PIO_MIXED = 4
PIO_GSU = 5
PIO_SD = 6
PIO_CONTINUOUS = 7
PIO_CTRL = $700800
PIO_HEARTBEAT = $700802
PIO_ROM_RESULT = $700804
PIO_AUDIO_BYTES = $7F14

ValidatePioStress:
    rep #$30
    .a16
    .i16
    lda #1
    sta pio_active
    stz pio_continuous
    stz pio_total_kib
    stz pio_total_kib+2
    stz pio_worker
    stz pio_audio
    stz pio_frames
    stz pio_rate
    lda #$FFFF
    sta pio_fail_bank
    lda #$ACE1
    sta pio_seed
    lda #$0000
    sta pio_source
    lda #$4000
    sta pio_dest
    sep #$20
    .a8
    lda #$7F
    sta pio_source+2
    sta pio_dest+2
    ; Avoid the SNES DMA/HDMA collision while testing the cartridge, not the PPU.
    stz HDMAEN
    rep #$20
    .a16
    ldy current_desc
    lda TestRegistry+TD_PARAM1,y
    sta pio_limit
    lda TestRegistry+TD_PARAM0,y
    cmp #PIO_CONTINUOUS
    bne :+
    lda #1
    sta pio_continuous
    lda #PIO_CPU
:
    sta pio_mode

@batch:
    lda #$FFFF
    sta pio_fail_bank
    stz pio_blocks
    stz pio_frames
    stz pio_rate
    lda pio_mode
    cmp #PIO_GSU
    bne :+
    jsr PioStartWorker
:
    lda pio_mode
    cmp #PIO_SD
    bne :+
    jsr PioStartAudio
:
    lda frame_counter
    sta pio_start_frame
    lda test_result
    bne :+
    jsr PioSetAnchors
    jsr PioCheckAnchors
    lda test_result
:
    beq @block
    jmp @finish
@block:
    jsr PioSelectBlock
    jsr PioMakePattern
    jsr PioSetGuards
    jsr PioTestBlock
    lda test_result
    beq :+
    jmp @finish
:
    jsr PioCheckGuards
    lda test_result
    beq :+
    jmp @finish
:
    jsr PioCheckAnchors
    lda test_result
    beq :+
    jmp @finish
:
    inc pio_blocks
    clc
    lda pio_total_kib
    adc #PIO_BLOCK_KIB
    sta pio_total_kib
    lda pio_total_kib+2
    adc #0
    sta pio_total_kib+2
    bcc :+
    ; Saturate rather than wrap the long-running verified-byte count.
    lda #$FFFF
    sta pio_total_kib
    sta pio_total_kib+2
:
    lda pio_mode
    cmp #PIO_GSU
    bne :+
    jsr PioCheckWorker
:
    lda pio_mode
    cmp #PIO_SD
    bne :+
    jsr PioDrainAudio
:
    lda test_result
    beq :+
    jmp @finish
:
    lda pio_continuous
    beq @limit
    jsr InputPoll
    lda joy_current
    bit #JOY_B
    beq :+
    lda #TEST_RESULT_STOPPED
    sta test_result
    jmp @finish
:
    lda pio_blocks
    and #7
    bne @limit
    jsr PioMeasure
    jsr RenderPioProgress
    jsr WaitFrame
    jsr PpuUploadTextMap
@limit:
    lda pio_blocks
    cmp pio_limit
    bcs @finish
    jmp @block

@finish:
    sep #$20
    .a8
    stz MEMSEL
    rep #$20
    .a16
    jsr PioMeasure
    jsr PioStopWorker
    jsr PioStopAudio
    lda pio_continuous
    beq @done
    lda test_result
    bne @done
    inc pio_mode
    lda pio_mode
    cmp #PIO_SD
    bcc :+
    stz pio_mode
:
    jmp @batch
@done:
    sep #$20
    .a8
    stz MEMSEL
    lda #$E0
    sta HDMAEN
    rep #$20
    .a16
    rts

PioSelectBlock:
    ; Alternate banks and include a burst ending at $FFFF.
    lda pio_blocks
    and #2
    beq :+
    lda #$C000
    bra @base
:
    lda #$4000
@base:
    sta pio_cart
    lda pio_blocks
    and #1
    ora #$70
    sta pio_fail_bank
    sep #$20
    .a8
    sta pio_cart+2
    sta pio_guard+2
    rep #$20
    .a16
    rts

PioSetAnchors:
    ; Independent anchors expose bank-select and A15 aliases across bursts.
    lda #$17E8
    sta $700810
    lda #$29D6
    sta $708810
    lda #$4BB4
    sta $710810
    lda #$936C
    sta $718810
    rts

.macro PIO_ANCHOR location, value
    .local good
    lda location
    cmp #value
    beq good
    sta last_actual
    lda #value
    sta last_expected
    lda #^location
    sta pio_fail_bank
    lda #.loword(location)
    jmp RecordFailure
good:
.endmacro

PioCheckAnchors:
    PIO_ANCHOR $700810, $17E8
    PIO_ANCHOR $708810, $29D6
    PIO_ANCHOR $710810, $4BB4
    PIO_ANCHOR $718810, $936C
    rts

PioMakePattern:
    ; A nonzero LFSR continues between blocks, so a stale block cannot pass.
    ldx #0
    lda pio_seed
@word:
    lsr
    bcc :+
    eor #$B400
:
    sta $7F0000,x
    inx
    inx
    cpx #PIO_BLOCK_BYTES
    bne @word
    sta pio_seed
    rts

PioSetGuards:
    ldy #0
    lda pio_cart
    sec
    sbc #2
    sta pio_guard
    lda #$3CC3
    sta [pio_guard],y
    lda pio_cart
    clc
    adc #PIO_BLOCK_BYTES
    sta pio_guard
    lda #$C33C
    sta [pio_guard],y
    rts

PioCheckGuards:
    ldy #0
    lda pio_cart
    sec
    sbc #2
    sta pio_guard
    lda [pio_guard],y
    cmp #$3CC3
    bne @low
    lda pio_cart
    clc
    adc #PIO_BLOCK_BYTES
    sta pio_guard
    lda [pio_guard],y
    cmp #$C33C
    bne @high
    rts
@low:
    sta last_actual
    lda #$3CC3
    bra @fail
@high:
    sta last_actual
    lda #$C33C
@fail:
    sta last_expected
    lda pio_guard
    jmp RecordFailure

PioTestBlock:
    lda pio_mode
    cmp #PIO_CPU
    bne :+
    jsr PioCopyCpu
    jmp PioVerifyCart
:
    cmp #PIO_DMA_READ
    bne :+
    jsr PioCopyCpu
    jsr PioVerifyCart
    lda test_result
    bne @done
    jsr PioPoisonWram
    jsr PioDmaRead
    jmp PioVerifyWram
:
    cmp #PIO_DMA_WRITE
    bne :+
    jsr PioPoisonCart
    jsr PioDmaWrite
    jmp PioVerifyCart
:
    cmp #PIO_TURNAROUND
    bne :+
    jmp PioTurnaround
:
    cmp #PIO_MIXED
    bne :+
    jmp PioMixed
:
    ; Both concurrent modes exercise both DMA directions.
    jsr PioPoisonCart
    jsr PioDmaWrite
    jsr PioVerifyCart
    lda test_result
    bne @done
    jsr PioPoisonWram
    jsr PioDmaRead
    jmp PioVerifyWram
@done:
    rts

PioCopyCpu:
    ldy #0
@burst:
.repeat 4
    lda [pio_source],y
    sta [pio_cart],y
    iny
    iny
.endrepeat
    cpy #PIO_BLOCK_BYTES
    bne @burst
    rts

PioPoisonCart:
    ldy #0
@word:
    lda [pio_source],y
    eor #$FFFF
    sta [pio_cart],y
    iny
    iny
    cpy #PIO_BLOCK_BYTES
    bne @word
    rts

PioPoisonWram:
    ldy #0
@word:
    lda [pio_source],y
    eor #$FFFF
    sta [pio_dest],y
    iny
    iny
    cpy #PIO_BLOCK_BYTES
    bne @word
    rts

PioVerifyCart:
    ldy #0
@word:
    lda [pio_cart],y
    cmp [pio_source],y
    bne PioDataFailure
    iny
    iny
    cpy #PIO_BLOCK_BYTES
    bne @word
    rts

PioVerifyWram:
    ldy #0
@word:
    lda [pio_dest],y
    cmp [pio_source],y
    bne PioDataFailure
    iny
    iny
    cpy #PIO_BLOCK_BYTES
    bne @word
    rts

PioTurnaround:
    ldy #0
@word:
    lda [pio_source],y
    sta [pio_cart],y
    lda [pio_cart],y
    cmp [pio_source],y
    bne PioDataFailure
    iny
    iny
    cpy #PIO_BLOCK_BYTES
    bne @word
    rts

PioDataFailure:
    sta last_actual
    lda [pio_source],y
    sta last_expected
    tya
    clc
    adc pio_cart
    jmp RecordFailure

PioMixed:
    sep #$20
    .a8
    lda #1
    sta MEMSEL
    rep #$20
    .a16
    ldy #0
@word:
    lda [pio_source],y
    sta [pio_cart],y
    lda [pio_cart],y
    cmp [pio_source],y
    beq :+
    jmp PioDataFailure
:
    iny
    iny
    ; Interleave every 16 words with the direct ROM and MMIO paths.
    tya
    and #$001F
    bne @next
    sep #$20
    .a8
    lda FX_VCR
    cmp #FX3_VCR_VALUE
    bne @bad_vcr
    lda $81FFFF
    cmp #$6F
    bne @bad_rom
    rep #$20
    .a16
@next:
    cpy #PIO_BLOCK_BYTES
    bne @word
    rts
@bad_vcr:
    rep #$20
    .a16
    and #$00FF
    sta last_actual
    lda #FX3_VCR_VALUE
    sta last_expected
    stz pio_fail_bank
    lda #FX_VCR
    jmp RecordFailure
@bad_rom:
    rep #$20
    .a16
    and #$00FF
    sta last_actual
    lda #$006F
    sta last_expected
    lda #$0081
    sta pio_fail_bank
    lda #$FFFF
    jmp RecordFailure

PioDmaRead:
    lda #$4000
    sta WMADDL
    lda #0
    bra PioDmaTransfer

PioDmaWrite:
    lda #0
    sta WMADDL
    lda #$80

PioDmaTransfer:
    sep #$20
    .a8
    sta DMAP0
    lda #$80
    sta BBAD0
    lda #1
    sta WMADDH
    lda pio_cart+2
    sta A1B0
    rep #$20
    .a16
    lda pio_cart
    sta A1T0L
    lda #PIO_BLOCK_BYTES
    sta DAS0L
    sep #$20
    .a8
    lda #1
    sta MDMAEN
    rep #$20
    .a16
    rts

PioStartWorker:
    lda #0
    sta PIO_CTRL
    sta PIO_HEARTBEAT
    sta PIO_ROM_RESULT
    sep #$20
    .a8
    lda #FX_BANK_FxKernel_PioWorker
    sta FX_PBR
    rep #$20
    .a16
    lda #FX_ENTRY_FxKernel_PioWorker
    sta FX_R15
    lda #1
    sta pio_worker
    lda #60
    sta timeout_count
@wait:
    jsr WaitFrame
    lda PIO_ROM_RESULT
    cmp #$006F
    beq @ready
    dec timeout_count
    bne @wait
    lda PIO_ROM_RESULT
    sta last_actual
    lda #$006F
    sta last_expected
    lda #$0070
    sta pio_fail_bank
    lda #$0804
    jmp PioTimeout
@ready:
    lda PIO_HEARTBEAT
    sta pio_heartbeat
    rts

PioCheckWorker:
    lda PIO_ROM_RESULT
    cmp #$006F
    bne @rom
    lda FX_R15
    beq @stopped
    lda PIO_HEARTBEAT
    cmp pio_heartbeat
    beq @stalled
    sta pio_heartbeat
    rts
@rom:
    sta last_actual
    lda #$006F
    sta last_expected
    lda #$0070
    sta pio_fail_bank
    lda #$0804
    jmp RecordFailure
@stopped:
    stz pio_fail_bank
    stz last_actual
    lda #1
    sta last_expected
    lda #FX_R15
    jmp RecordFailure
@stalled:
    lda #$0070
    sta pio_fail_bank
    lda #$0802
    jmp PioTimeout

PioStopWorker:
    lda pio_worker
    beq @done
    stz pio_worker
    lda #1
    sta PIO_CTRL
    lda #60
    sta timeout_count
@wait:
    jsr WaitFrame
    lda FX_R15
    beq @done
    dec timeout_count
    bne @wait
    sep #$20
    .a8
    stz FX_SFR
    rep #$20
    .a16
    lda test_result
    cmp #TEST_RESULT_FAIL
    beq @done
    cmp #TEST_RESULT_TIMEOUT
    beq @done
    stz pio_fail_bank
    lda #FX_R15
    jmp PioTimeout
@done:
    rts

PioStartAudio:
    lda #$FFFE
    sta AUDIO_ASSET
    sep #$20
    .a8
    lda STAT78
    and #$10
    beq :+
    lda #1
:
    sta AUDIO_FLAGS
    stz AUDIO_LEVEL
    stz AUDIO_ERROR
    lda #1
    sta AUDIO_COMMAND
    rep #$20
    .a16
    lda #1
    sta pio_audio
    ldy current_desc
    lda TestRegistry+TD_TIMEOUT,y
    sta timeout_count
@poll:
    jsr WaitFrame
    sep #$20
    .a8
    lda AUDIO_STATUS
    cmp #6
    beq @error
    lda AUDIO_PAGE
    cmp #4
    bcc @ready
    rep #$20
    .a16
    dec timeout_count
    bne @poll
    stz pio_fail_bank
    lda #AUDIO_STATUS
    jmp PioTimeout
@error:
    lda AUDIO_ERROR
    cmp #1
    bne PioAudioFailure
    rep #$20
    .a16
    lda #TEST_RESULT_SKIPPED
    sta test_result
    rts
@ready:
    rep #$20
    .a16
    lda PIO_AUDIO_BYTES
    sta pio_audio_start
    lda PIO_AUDIO_BYTES+2
    sta pio_audio_start+2
    rts

PioAudioFailure:
    rep #$20
    .a16
    and #$00FF
    sta last_actual
    stz last_expected
    stz pio_fail_bank
    lda #AUDIO_ERROR
    jmp RecordFailure

PioDrainAudio:
    ; Four pages per block force multiple FIFO refills during a 1 MiB batch.
    ldx #4
@page:
    lda #30
    sta timeout_count
@poll:
    sep #$20
    .a8
    stz AUDIO_LEVEL
    lda AUDIO_STATUS
    cmp #6
    beq @error
    lda AUDIO_PAGE
    cmp #4
    bcc @claim
    rep #$20
    .a16
    dec timeout_count
    beq @timeout
    jsr WaitFrame
    bra @poll
@claim:
    sta AUDIO_PAGE
    lda #$FF
    sta AUDIO_PAGE
    rep #$20
    .a16
    dex
    bne @page
    rts
@error:
    .a8
    lda AUDIO_ERROR
    jmp PioAudioFailure
@timeout:
    .a16
    stz pio_fail_bank
    lda #AUDIO_PAGE
    jmp PioTimeout

PioStopAudio:
    lda pio_audio
    beq @done
    stz pio_audio
    ; A completed SD stress test must have observed fresh media traffic.
    lda test_result
    bne @stop
    lda PIO_AUDIO_BYTES
    cmp pio_audio_start
    bne @stop
    lda PIO_AUDIO_BYTES+2
    cmp pio_audio_start+2
    bne @stop
    stz last_actual
    lda #1
    sta last_expected
    stz pio_fail_bank
    lda #PIO_AUDIO_BYTES
    jsr RecordFailure
@stop:
    sep #$20
    .a8
    lda #$FF
    sta AUDIO_PAGE
    stz AUDIO_COMMAND
    rep #$20
    .a16
    ldy current_desc
    lda TestRegistry+TD_TIMEOUT,y
    sta timeout_count
@wait:
    jsr WaitFrame
    sep #$20
    .a8
    lda AUDIO_STATUS
    beq @idle
    rep #$20
    .a16
    dec timeout_count
    bne @wait
    lda test_result
    cmp #TEST_RESULT_FAIL
    beq @done
    cmp #TEST_RESULT_TIMEOUT
    beq @done
    stz pio_fail_bank
    lda #AUDIO_STATUS
    jmp PioTimeout
@idle:
    rep #$20
    .a16
@done:
    rts

PioTimeout:
    sta last_address
    lda #TEST_RESULT_TIMEOUT
    sta test_result
    rts

PioMeasure:
    ; Goodput includes pattern generation and verification; NMI counts frames,
    ; not PIO cycles. A 16 KiB DMA is shorter than one NTSC or PAL frame.
    lda frame_counter
    sec
    sbc pio_start_frame
    sta pio_frames
    bne :+
    lda #1
    sta pio_frames
:
    ldx pio_blocks
    beq @zero
    sep #$20
    .a8
    lda STAT78
    and #$10
    bne @pal
    rep #$20
    .a16
    lda #0
@ntsc_sum:
    clc
    adc #375
    dex
    bne @ntsc_sum
    lsr
    lsr
    bra @divide
@pal:
    rep #$20
    .a16
    lda #0
@pal_sum:
    clc
    adc #625
    dex
    bne @pal_sum
    lsr
    lsr
    lsr
@divide:
    ldx #0
@quotient:
    cmp pio_frames
    bcc @rate
    sec
    sbc pio_frames
    inx
    bra @quotient
@rate:
    stx pio_rate
    rts
@zero:
    stz pio_rate
    rts

; The rate is stored in hundredths of MiB/s.
TextPrintPioRate:
    lda pio_rate
    ldy #0
@hundreds:
    cmp #100
    bcc @fraction
    sec
    sbc #100
    iny
    bra @hundreds
@fraction:
    pha
    tya
    jsr TextPrintTwoDigits
    lda #'.'
    jsr TextPutChar
    pla
    jmp TextPrintTwoDigits

TextPrintTwoDigits:
    ldy #0
@tens:
    cmp #10
    bcc @units
    sec
    sbc #10
    iny
    bra @tens
@units:
    pha
    tya
    clc
    adc #'0'
    jsr TextPutChar
    pla
    clc
    adc #'0'
    jmp TextPutChar

RenderPioStats:
    TEXT_AT 1, 14, StrPioKib
    lda pio_total_kib+2
    jsr TextPrintHex16
    lda pio_total_kib
    jsr TextPrintHex16
    TEXT_AT 1, 15, StrPioFrames
    lda pio_frames
    jsr TextPrintHex16
    TEXT_AT 1, 16, StrPioRate
    jsr TextPrintPioRate
    TEXT_AT 1, 17, StrPioErrors
    lda test_result
    cmp #TEST_RESULT_FAIL
    beq @one_error
    cmp #TEST_RESULT_TIMEOUT
    beq @one_error
    lda #0
    bra @print_errors
@one_error:
    lda #1
@print_errors:
    jsr TextPrintHex16
    lda test_result
    cmp #TEST_RESULT_FAIL
    beq @bank
    cmp #TEST_RESULT_TIMEOUT
    bne @done
@bank:
    TEXT_AT 1, 13, StrPioBank
    lda pio_fail_bank
    jsr TextPrintHex16
@done:
    rts

RenderPioProgress:
    jsr TextClearMap
    TEXT_AT 1, 1, StrTitle
    TEXT_AT 1, 4, StrPioContinuous
    lda pio_mode
    asl
    tay
    lda #((6 * 32 + 1) * 2)
    jsr TextSetCursor
    ldx PioModeNames,y
    jsr TextPrint
    jsr RenderPioStats
    TEXT_AT 1, 23, StrPioStop
    rts
