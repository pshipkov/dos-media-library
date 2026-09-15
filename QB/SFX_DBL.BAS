' continuous glitch-free playback of arbitrary size WAV files using
' Sound Blaster 16 compatible hardware
'
' Features:
'   - high-speed auto-init DMA for maximum throughput
'   - double-buffered streaming
'   - interrupt-driven automatic chunk loading and buffer switching
'     for minimal CPU overhead
'
' Requirements:
'   - Sound Blaster 16 (DSP 4.x+)
'   - SET BLASTER=A220 I5 D1 H5 (or similar)
'   - 16-bit signed stereo WAV file
'
' Hardware constants reference:
'   DSP ports: Reset=&H6, Read=&HA, Write=&HC, Status=&HE, Ack16=&HF
'   DSP cmds:  GetVer=&HE1, SetRate=&H41, 16bitAuto=&HB6, Stereo=&H30, Pause=&HD5
'   PIC ports: Mask=&H21, EOI=&H20
'   mixer:     AddrPort=+4, DataPort=+5, MasterVol=&H22, LineVol=&H2E

DECLARE FUNCTION ResetDSP% (port%)
DECLARE FUNCTION ToUnsigned& (signedint%)
DECLARE SUB WriteDSP (port%, byte%)

'configuration
CONST BUFFERSIZE = 16000  'buffer size in bytes (larger = more margin for slow disks)

'initialization
CLS
PRINT "Continuous glitch-free playback of arbitrary size WAV files using"
PRINT "Sound Blaster 16 or compatible hardware via double-buffered,"
PRINT "interrupt-driven streaming in auto-init DMA mode. Only 16-bit"
PRINT "stereo WAV files are supported at this time for code simplicity."
PRINT
'detect Sound Blaster or compatible hardware
DIM port AS INTEGER, irq AS INTEGER, dma AS INTEGER
GOSUB DetectSoundBlaster

'setup IRQ handler
DIM isrCode(19) AS STRING * 1   'machine code for ISR
DIM bufferReady AS INTEGER      'flag set by interrupt service routine (ISR) when buffer done
DIM savedVector(3) AS INTEGER   'original IRQ vector backup
GOSUB BuildISR                  'build interrupt service routine
GOSUB SaveIRQ                   'save original IRQ pointer
GOSUB InstallIRQ                'install new IRQ pointer

'load WAV file
DIM wavHeader(21) AS INTEGER
DIM sHead AS STRING * 44
DIM wavLength AS LONG, wavSampleRate AS LONG
filename$ = "C:\DEV\RES\16_44_S.WAV"
OPEN filename$ FOR BINARY AS #1
IF LOF(1) = 0 THEN PRINT "ERROR: Cannot open file or file is empty": END

GET #1, 1, sHead
GOSUB ValidateWAV

'setup double buffers
DIM buffer(1) AS STRING * BUFFERSIZE
totalBlocks = wavLength \ BUFFERSIZE
remainder = wavLength - totalBlocks * BUFFERSIZE
IF remainder THEN totalBlocks = totalBlocks + 1

'pre-load both buffers
GET #1, 45, buffer(0)             'skip 44-byte WAV header
GET #1, , buffer(1)
wavLength = wavLength - BUFFERSIZE - BUFFERSIZE
IF wavLength < 0 THEN
    PRINT "ERROR: WAV file too small for double-buffer streaming": CLOSE : END
END IF

'configure hardware
GOSUB SetVolume

'enable IRQ in PIC
picMask% = INP(&H21)
picMask% = picMask% AND (&HFF - 2 ^ irq)
OUT &H21, picMask%

dummy = ResetDSP%(port)
GOSUB ConfigureDMA

'main playback loop
currentBuf% = 0
blocksPlayed = 1
isLastBlock = 0

DO
    IF bufferReady THEN
        bufferReady = 0
        
        'acknowledge SB interrupt (port offset &HF for 16-bit)
        ack16% = INP(port + &HF)
        'send EOI to PIC
        OUT &H20, &H20
        
        'exit after playing last block
        IF isLastBlock THEN EXIT DO
        
        'check if more data available
        IF wavLength <= 0 THEN
            isLastBlock = 1
            GOTO SkipLoad
        END IF
        
        'load next buffer
        GET #1, , buffer(currentBuf%)
        
        'note: zero-padding final buffer skipped - hardware doesn't care
        'about trailing data since we exit immediately after last block

SkipLoad:
        wavLength = wavLength - BUFFERSIZE
        IF currentBuf% = 0 THEN currentBuf% = 1 ELSE currentBuf% = 0
        blocksPlayed = blocksPlayed + 1
        
        'update display every 4 buffers to reduce screen I/O overhead
        IF blocksPlayed MOD 4 = 0 THEN
            LOCATE 17, 1
            PRINT USING "playback progress: ###%"; blocksPlayed / totalBlocks * 100
        END IF
        
        IF INKEY$ <> "" THEN EXIT DO
    END IF
LOOP

'final display update
LOCATE 17, 1
PRINT USING "playback progress : ###%"; 100

WriteDSP port, &HD5         'DSP pause 16-bit command
dummy = ResetDSP%(port)

'mask IRQ in PIC
picMask% = INP(&H21)
picMask% = picMask% OR 2 ^ irq
OUT &H21, picMask%

GOSUB RestoreIRQ                'restore original IRQ pointer
CLOSE

END

'subroutines

'detect Sound Blaster from BLASTER environment
DetectSoundBlaster:
FOR i% = 1 TO LEN(ENVIRON$("BLASTER"))
    SELECT CASE MID$(ENVIRON$("BLASTER"), i%, 1)
        CASE "A"
            port = VAL("&H" + MID$(ENVIRON$("BLASTER"), i% + 1, 3))
        CASE "I"
            irq = VAL(MID$(ENVIRON$("BLASTER"), i% + 1, 1))
        CASE "D"
            dma8 = VAL(MID$(ENVIRON$("BLASTER"), i% + 1, 1))
        CASE "H"
            dma = VAL(MID$(ENVIRON$("BLASTER"), i% + 1, 1))
        CASE ELSE
    END SELECT
NEXT
IF dma = 0 THEN PRINT "ERROR: 16-bit DMA channel (H parameter) not set in BLASTER environment": END
PRINT "Sound Blaster configuration:"
PRINT "PORT: "; HEX$(port); "h"
PRINT "IRQ: "; LTRIM$(STR$(irq))
PRINT "DMA (16-bit): "; LTRIM$(STR$(dma))

'get DSP version (command &HE1)
DO: LOOP WHILE INP(port + 12) AND &H80
OUT port + 12, &HE1

WAIT (port + &HE), &H80
DO: dspMajor% = INP(port + 10): LOOP UNTIL dspMajor% <> &HAA

WAIT (port + &HE), &H80
DO: dspMinor% = INP(port + 10): LOOP UNTIL dspMinor% <> &HAA

IF dspMajor% < 4 THEN PRINT "ERROR: Sound Blaster 16 or higher required (DSP 4.x+)": END
PRINT "DSP version: "; LTRIM$(STR$(dspMajor%)); "."; LTRIM$(STR$(dspMinor%))
PRINT
RETURN


'configure DMA and DSP for playback
ConfigureDMA:
SELECT CASE dma
    CASE 5
        PgPort% = &H8B: AddPort% = &HC4: LenPort% = &HC6: ModeReg% = &H59
    CASE 6
        PgPort% = &H89: AddPort% = &HC8: LenPort% = &HCA: ModeReg% = &H5A
    CASE 7
        PgPort% = &H8A: AddPort% = &HCC: LenPort% = &HCE: ModeReg% = &H5B
    CASE ELSE
        PRINT "ERROR: Invalid 16-bit DMA channel (must be 5, 6, or 7)": END
END SELECT

'calculate DMA buffer address
L& = BUFFERSIZE
L& = L& * 2 - 1
segment& = ToUnsigned(VARSEG(buffer(0)))
offset& = ToUnsigned(VARPTR(buffer(0)))
lineAddr& = segment& * 16 + offset&
page% = lineAddr& / 65535.99999999991#
bufferOffs& = (lineAddr& / 2) MOD 65535.99999999991#
Lengthlo% = ((L& \ 2) AND &HFF)
Lengthhi% = (((L& \ 2) AND &HFF00) \ &H100)
Lengthlo1% = ((L& \ 4) AND &HFF)
Lengthhi1% = (((L& \ 4) AND &HFF00) \ &H100)

'program DMA controller
OUT &HD8, 0                                     'clear flip flop
OUT &HD6, ModeReg%                              'set mode (auto-init)
OUT AddPort%, (bufferOffs& AND &HFF)            'buffer offset lo
OUT AddPort%, (bufferOffs& AND &HFF00) \ &H100  'buffer offset hi
OUT PgPort%, page%                              'page register
OUT LenPort%, Lengthlo%                         'DMA count lo
OUT LenPort%, Lengthhi%                         'DMA count hi
OUT &HD4, dma - 4                               'unmask DMA channel

'program DSP
FreqHi% = (wavSampleRate& AND &HFF00&) \ &H100
FreqLo% = wavSampleRate& AND &HFF
WriteDSP port, &H41                         'set output sample rate
WriteDSP port, FreqHi%
WriteDSP port, FreqLo%
WriteDSP port, &HB6                         '16-bit DAC, auto-init
WriteDSP port, &H30                         '16-bit signed stereo
WriteDSP port, Lengthlo1%
WriteDSP port, Lengthhi1%
RETURN


'build ISR machine code
BuildISR:
'ISR sets bufferReady=1 when called by SB interrupt
fseg& = ToUnsigned&(VARSEG(bufferReady))
foff& = ToUnsigned&(VARPTR(bufferReady))

'x86 machine code: push regs, set flag=1, pop regs, iret
isrCode(0) = CHR$(&H50)                          ' push ax
isrCode(1) = CHR$(&H53)                          ' push bx
isrCode(2) = CHR$(&H1E)                          ' push ds
isrCode(3) = CHR$(&HB8)                          ' mov ax, <segment>
isrCode(4) = CHR$(fseg& AND &HFF)
isrCode(5) = CHR$((fseg& AND &HFF00) / 256)
isrCode(6) = CHR$(&H8E)                          ' mov ds, ax
isrCode(7) = CHR$(&HD8)
isrCode(8) = CHR$(&HBB)                          ' mov bx, <offset>
isrCode(9) = CHR$(foff& AND &HFF)
isrCode(10) = CHR$((foff& AND &HFF00) / 256)
isrCode(11) = CHR$(&HC7)                         ' mov word [bx], 1
isrCode(12) = CHR$(7)
isrCode(13) = CHR$(1)
isrCode(14) = CHR$(0)
isrCode(15) = CHR$(&H1F)                         ' pop ds
isrCode(16) = CHR$(&H5B)                         ' pop bx
isrCode(17) = CHR$(&H58)                         ' pop ax
isrCode(18) = CHR$(&HCF)                         ' iret
RETURN


'install new IRQ vector
InstallIRQ:
s& = ToUnsigned&(VARSEG(isrCode(0)))
o& = ToUnsigned&(VARPTR(isrCode(0)))

DEF SEG = 0
c% = (irq + 8) * 4
POKE c% + 0, o& AND &HFF
POKE c% + 1, (o& AND &HFF00) / 256
POKE c% + 2, s& AND &HFF
POKE c% + 3, (s& AND &HFF00) / 256
DEF SEG
RETURN


'save original IRQ vector
SaveIRQ:
DEF SEG = 0
FOR a = 0 TO 3
    savedVector(a) = PEEK((8 + irq) * 4 + a)
NEXT
DEF SEG
RETURN


'restore original IRQ vector
RestoreIRQ:
DEF SEG = 0
FOR a = 0 TO 3
    POKE (8 + irq) * 4 + a, savedVector(a)
NEXT
DEF SEG
RETURN


'parse and validate WAV header
ValidateWAV:
'copy header string to integer array
DEF SEG = ToUnsigned&(VARSEG(wavHeader(0)))
ptr& = ToUnsigned&(VARPTR(wavHeader(0)))
FOR a% = 0 TO 43: POKE ptr& + a%, ASC(MID$(sHead, a% + 1, 1)): NEXT
DEF SEG

IF UCASE$(MKI$(wavHeader(0)) + MKI$(wavHeader(1))) <> "RIFF" THEN PRINT "ERROR: Not a valid RIFF file": END
IF UCASE$(MKI$(wavHeader(4)) + MKI$(wavHeader(5))) <> "WAVE" THEN PRINT "ERROR: Not a valid WAV file": END
IF wavHeader(10) <> 1 THEN PRINT "ERROR: Only PCM format supported": END
IF wavHeader(11) <> 2 THEN PRINT "ERROR: Only stereo files supported": END
wavSampleRate = ToUnsigned(wavHeader(12) + wavHeader(13) * 65535.99999999991#)
IF wavHeader(17) <> 16 THEN PRINT "ERROR: Only 16-bit audio supported": END
IF UCASE$(MKI$(wavHeader(18)) + MKI$(wavHeader(19))) <> "DATA" THEN PRINT "ERROR: DATA chunk not found": END
wavLength = ToUnsigned(wavHeader(20)) + ToUnsigned(wavHeader(21)) * 65535.99999999991#

PRINT "WAV file: "; filename$
PRINT "data size: "; LTRIM$(STR$(wavLength)); " bytes"
PRINT "sample rate: "; LTRIM$(STR$(wavSampleRate)); " Hz"
playtime# = wavLength / wavSampleRate / wavHeader(16)
PRINT USING "duration: ##.## seconds"; playtime#
RETURN


'set mixer volume
SetVolume:
OUT port + 4, &H22                          'master volume register
OUT port + 5, (15 + 15 * 16) AND &HFF       'left=15, right=15 (0-15 each, max)
OUT port + 4, &H2E                          'line volume register
OUT port + 5, (15 + 15 * 16) AND &HFF
RETURN

'functions

FUNCTION ResetDSP% (port%)
    ct = 0: stat = 0: ready = &HAA
    OUT port% + &H6, 1
    DO
        OUT port% + &H6, 0
        stat = INP(port% + &HE)
        stat = INP(port% + &HA)
        IF stat = ready THEN EXIT DO
        ct = ct + 1
    LOOP WHILE ct < 100
    IF stat = ready THEN ResetDSP% = 1 ELSE ResetDSP% = 0
END FUNCTION

FUNCTION ToUnsigned& (signedint%)
    IF signedint% < 0 THEN
        ToUnsigned& = CLNG(signedint% + 65535.99999999991#)
    ELSE
        ToUnsigned& = CLNG(signedint%)
    END IF
END FUNCTION

SUB WriteDSP (port%, byte%)
    DO: LOOP WHILE INP(port% + 12) AND &H80
    OUT port% + 12, byte%
END SUB

