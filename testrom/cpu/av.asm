.segment "CODE"

; The fixtures validate the cartridge stream boundary, not SPC or PPU rendering.
AUDIO_COMMAND = $7F00
AUDIO_ASSET = $7F01
AUDIO_FLAGS = $7F03
AUDIO_STATUS = $7F04
AUDIO_ERROR = $7F05
AUDIO_PAGE = $7F06
AUDIO_LEVEL = $7F08
VIDEO_COMMAND = $7F40
VIDEO_ASSET = $7F41
VIDEO_STATUS = $7F43
VIDEO_ERROR = $7F44
VIDEO_PAGE = $7F45
VIDEO_ACTIVE = $7F46
VIDEO_FLAGS = $7F47
VIDEO_TILE_BYTES = $7F4C
VIDEO_FRAME_BYTES = $7F4E

ValidateAudio:
    rep #$20
    .a16
    ldy current_desc
    lda TestRegistry+TD_TIMEOUT,y
    sta timeout_count
    lda #$FFFE
    sta AUDIO_ASSET
    sep #$20
    .a8
    stz AUDIO_FLAGS
    stz AUDIO_LEVEL
    stz AUDIO_ERROR
    lda #1
    sta AUDIO_COMMAND
@poll:
    rep #$20
    .a16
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
    lda #TEST_RESULT_TIMEOUT
    sta test_result
    jmp @cleanup
@error:
    lda AUDIO_ERROR
    cmp #1
    beq @skip
    rep #$20
    .a16
    and #$00FF
    sta last_actual
    lda #AUDIO_ERROR
    jsr RecordFailure
    jmp @cleanup
@skip:
    rep #$20
    .a16
    lda #TEST_RESULT_SKIPPED
    sta test_result
    jmp @cleanup
@ready:
    sta AUDIO_PAGE
    rep #$20
    .a16
    and #$00FF
    xba
    asl
    asl
    tax
    lda $6001,x
    cmp #$1200
    bne @bad_data
    lda $6003,x
    and #$00FF
    cmp #$0034
    bne @bad_tail
    jmp @cleanup
@bad_data:
    sta last_actual
    lda #$1200
    sta last_expected
    lda #$6001
    jsr RecordFailure
    jmp @cleanup
@bad_tail:
    sta last_actual
    lda #$0034
    sta last_expected
    lda #$6003
    jsr RecordFailure
@cleanup:
    sep #$20
    .a8
    lda #$FF
    sta AUDIO_PAGE
    stz AUDIO_COMMAND
    rep #$20
    .a16
    lda #180
    sta timeout_count
@stopping:
    jsr WaitFrame
    sep #$20
    .a8
    lda AUDIO_STATUS
    beq @stopped
    rep #$20
    .a16
    dec timeout_count
    bne @stopping
    lda #TEST_RESULT_TIMEOUT
    sta test_result
    rts
@stopped:
    rep #$20
    .a16
    rts

ValidateVideo:
    rep #$20
    .a16
    ldy current_desc
    lda TestRegistry+TD_TIMEOUT,y
    sta timeout_count
    lda #$FFFE
    sta VIDEO_ASSET
    sep #$20
    .a8
    lda #1
    sta VIDEO_COMMAND
@poll:
    rep #$20
    .a16
    jsr WaitFrame
    sep #$20
    .a8
    lda VIDEO_STATUS
    cmp #4
    beq @error
    lda VIDEO_PAGE
    cmp #2
    bcc @ready
    rep #$20
    .a16
    dec timeout_count
    bne @poll
    lda #TEST_RESULT_TIMEOUT
    sta test_result
    jmp @release
@error:
    lda VIDEO_ERROR
    cmp #1
    beq @skip
    rep #$20
    .a16
    and #$00FF
    sta last_actual
    lda #VIDEO_ERROR
    jsr RecordFailure
    jmp @release
@skip:
    rep #$20
    .a16
    lda #TEST_RESULT_SKIPPED
    sta test_result
    jmp @release
@ready:
    sta VIDEO_PAGE
    cmp VIDEO_ACTIVE
    bne @bad_claim
    rep #$20
    .a16
    and #$00FF
    beq :+
    lda #$8000
:
    tax
    lda $710000,x
    cmp #$A55A
    bne @bad_data
    lda VIDEO_TILE_BYTES
    cmp #32
    bne @bad_tiles
    lda VIDEO_FRAME_BYTES
    cmp #1856
    bne @bad_size
    jmp @release
@bad_claim:
    rep #$20
    .a16
    lda #VIDEO_ACTIVE
    jsr RecordFailure
    jmp @release
@bad_data:
    sta last_actual
    lda #$A55A
    sta last_expected
    lda #$0000
    jsr RecordFailure
    jmp @release
@bad_tiles:
    sta last_actual
    lda #32
    sta last_expected
    lda #VIDEO_TILE_BYTES
    jsr RecordFailure
    jmp @release
@bad_size:
    sta last_actual
    lda #1856
    sta last_expected
    lda #VIDEO_FRAME_BYTES
    jsr RecordFailure
@release:
    sep #$20
    .a8
    lda #$FF
    sta VIDEO_PAGE
    lda #2
    sta VIDEO_COMMAND
    rep #$20
    .a16
    lda #180
    sta timeout_count
@unlock:
    jsr WaitFrame
    sep #$20
    .a8
    lda VIDEO_FLAGS
    and #$80
    bne @locked
    lda VIDEO_STATUS
    beq @done
@locked:
    rep #$20
    .a16
    dec timeout_count
    bne @unlock
    lda #TEST_RESULT_TIMEOUT
    sta test_result
    rts
@done:
    rep #$20
    .a16
    rts
