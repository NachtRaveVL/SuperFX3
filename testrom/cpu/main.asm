; NR-RetroWorks SuperFX3 diagnostic ROM
.setcpu "65816"
.smart

.include "snes.inc"
.include "fx3.inc"
.include "test_abi.inc"
.include "geometry.inc"
.include "fx_entries.inc"
.include "test_registry.inc"

.include "vars.asm"
.include "text.asm"
.include "ppu.asm"
.include "background.asm"
.include "input.asm"
.include "runner.asm"
.include "av.asm"
.include "ui.asm"
.include "pio_stress.asm"
.include "startup.asm"

.include "gsu_expected.inc"

.segment "RODATA"

StrTitle:        .byte "NR-RETROWORKS FX3 TEST SUITE", 0
StrMenuHelpA:    .byte "A RUN TEST", 0
StrMenuHelpStart:.byte "START FACTORY", 0
StrASelect:      .byte "A RUN SELECTED TEST", 0
StrStartAll:     .byte "START FACTORY TEST", 0
StrRunning:      .byte "RUNNING", 0
StrResult:       .byte "RESULT", 0
StrPass:         .byte "PASS", 0
StrFail:         .byte "FAIL", 0
StrTimeout:      .byte "TIMEOUT", 0
StrSkipped:      .byte "SKIPPED - NO SD", 0
StrSkipCount:    .byte "SKIP TESTS 0X", 0
StrSaveToken:    .byte "SAVE TOKEN 0X", 0
StrColdHelp:     .byte "Y COLD SAVE TEST", 0
StrColdNeeded:   .byte "COLD BOOT THEN PRESS Y", 0
StrTokenCheck:   .byte "MATCH TOKEN TO STAGE 1", 0
StrReboot:       .byte "COLD BOOT REQUIRED", 0
StrStopped:      .byte "STOPPED", 0
StrPioKib:       .byte "CHECKED KIB 0X", 0
StrPioFrames:    .byte "BATCH FRAMES 0X", 0
StrPioRate:      .byte "GOODPUT MIB/S ", 0
StrPioBank:      .byte "BUS BANK 0X", 0
StrPioErrors:    .byte "ERRORS (COUNT) 0X", 0
StrPioContinuous:.byte "PIO CONTINUOUS STRESS", 0
StrPioStop:      .byte "B STOP AFTER BLOCK", 0
StrPioCpu:       .byte "CPU BURST", 0
StrPioDmaRead:   .byte "DMA READ", 0
StrPioDmaWrite:  .byte "DMA WRITE", 0
StrPioTurn:      .byte "TURNAROUND", 0
StrPioMixed:     .byte "MIXED ACCESS", 0
StrPioGsu:       .byte "CONCURRENT GSU", 0
StrPioSd:        .byte "CONCURRENT SD", 0
PioModeNames:
    .word StrPioCpu, StrPioDmaRead, StrPioDmaWrite, StrPioTurn
    .word StrPioMixed, StrPioGsu, StrPioSd

StrExpected:     .byte "EXPECT WORD 0X", 0
StrActual:       .byte "ACTUAL WORD 0X", 0
StrAddress:      .byte "BYTE ADDR   0X", 0
StrARunAgain:    .byte "A RUN AGAIN", 0
StrBBack:        .byte "B BACK", 0
StrRunAll:       .byte "FACTORY TEST", 0
StrPassCount:    .byte "PASS TESTS 0X", 0
StrFailCount:    .byte "FAIL TESTS 0X", 0
StrTimeoutCount: .byte "TIMEOUTS   0X", 0
StrLastFailure:  .byte "FIRST FAILURE", 0
StrAllPassed:    .byte "STAGE 1 PASS", 0

; Column stride is 20 tiles * 64 bytes = $0500.
Fx3ColumnOffsets:
.repeat 27, I
    .word I * $0500
.endrepeat

; Exact pattern used by the firmware's FX3 CLEAR commands.
Fx3ClearPattern:
    .byte $FF,$00,$FF,$00,$FF,$00,$FF,$00,$FF,$00,$FF,$00,$FF,$00,$FF,$00
    .byte $00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00
    .byte $00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00
    .byte $00,$FF,$00,$FF,$00,$FF,$00,$FF,$00,$FF,$00,$FF,$00,$FF,$00,$FF

; One 8bpp pixel at x=0, y=0 with color $5A. The GSU planar cache maps
; the pixel into bit 7 of planes 1, 3, 4, and 6.
PlotExpectedTile:
    .byte $00,$80,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00
    .byte $00,$80,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00
    .byte $80,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00
    .byte $80,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00,$00

PlotExpectedPattern:
    .incbin "generated/plot_pattern8bpp.bin"
PlotExpectedPatternEnd:

; Tile 1 on BG1 is reserved as an always-transparent 8bpp tile. The BG1 map
; points here everywhere except the single visual-result slot.
Blank8bppTile:
.repeat 64
    .byte $00
.endrepeat
Blank8bppTileEnd:

.segment "FONT"
Font4bpp:
    .incbin "generated/font4bpp.bin"
Font4bppEnd:

DiagnosticPalette:
    .incbin "generated/palette.bin"
DiagnosticPaletteEnd:

.segment "EXHEADER"
    .byte "NRFX3D"
    .res 7, $00
    .byte $07               ; 128 KiB FX SRAM
    .byte $00               ; Special version
    .byte $00               ; Chipset subtype

.segment "HEADER"
    .byte "NR FX3 DIAGNOSTIC    "
    .byte $20               ; FX3 uses the LoROM header location.
    .byte $18               ; FX3 with persistent SRAM
    .byte DIAG_ROM_HEADER_SIZE
    .byte $00               ; Standard header RAM size is unused
    .byte $01               ; North America
    .byte $00               ; Developer ID
    .byte $00               ; Version
    .word $0000             ; Checksum complement, patched by build.py
    .word $0000             ; Checksum, patched by build.py

.segment "VECTORS"
    .word $0000             ; $FFE0 unused
    .word $0000             ; $FFE2 unused
    .word IrqHandler        ; $FFE4 COP
    .word IrqHandler        ; $FFE6 BRK
    .word IrqHandler        ; $FFE8 ABORT
    .word NmiHandler        ; $FFEA NMI
    .word $0000             ; $FFEC unused
    .word IrqHandler        ; $FFEE IRQ
    .word $0000             ; $FFF0 unused
    .word $0000             ; $FFF2 unused
    .word IrqHandler        ; $FFF4 COP
    .word $0000             ; $FFF6 unused
    .word IrqHandler        ; $FFF8 ABORT
    .word NmiHandler        ; $FFFA NMI
    .word Reset             ; $FFFC RESET
    .word IrqHandler        ; $FFFE IRQ/BRK
