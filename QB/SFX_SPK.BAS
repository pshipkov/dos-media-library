' PC speaker 1-bit audio playback of arbitrary size WAV files
' via double-buffered streaming
'
' Features:
'   - plays any WAV file format (8/16-bit, mono/stereo)
'   - converts audio to 1-bit PWM for PC speaker output
'   - uses INT 1Ch (user timer tick) for sample timing
'   - dynamically generated x86 assembly ISR
'
' Requirements:
'   - PC with internal speaker
'   - WAV file (PCM format)
'
' Hardware constants reference:
'   PIT ports: Control=&H43, Channel0=&H40
'   Speaker:   PortB=&H61 (bit 1 = speaker data)
'   INT 1Ch:   Vector at 0000:0070 (user timer tick)

DECLARE FUNCTION ToUnsigned& (signedint%)

'configuration
CONST BUFFERSIZE = 16000  'buffer size in bytes (max 32760)

'initialization
CLS
PRINT "Continuous playback of arbitrary size WAV files using PC Speaker 1-bit audio"
PRINT "(bit-banging method) via double-buffered, interrupt-driven streaming. 8-bit"
PRINT "and 16-bit, mono and stereo, WAV files are supported."
PRINT

'load and validate WAV file
DIM wavHeader(21) AS INTEGER
DIM headerStr AS STRING * 44
DIM dataLength AS LONG, sampleRate AS LONG
DIM audioMode AS INTEGER
filename$ = "C:\DEV\RES\16_44_S.WAV"
GOSUB ValidateWAV

'build assembly ISR
DIM asmCode(144) AS INTEGER
GOSUB BuildISR

'install interrupt handler
GOSUB InstallISR

'main playback loop
totalBuffers% = numBuffers%
lastProgress% = -1

DO
    'read buffers remaining from ISR shared memory
    buffersRemaining% = asmCode(3)
    buffersPlayed% = totalBuffers% - buffersRemaining%
    
    'update display every few buffers to reduce screen I/O overhead
    currentProgress% = (buffersPlayed% * 100) \ totalBuffers%
    IF currentProgress% <> lastProgress% AND currentProgress% MOD 4 = 0 THEN
        LOCATE 10, 1
        PRINT USING "playback progress: ###%"; currentProgress%
        lastProgress% = currentProgress%
    END IF
    
    'check for end of playback (ISR sets buffersRemaining to -1 when done)
    IF buffersRemaining% < 0 THEN EXIT DO
    
    IF INKEY$ <> "" THEN EXIT DO
LOOP

'final display update
LOCATE 10, 1
PRINT USING "playback progress: ###%"; 100

END

'subroutines

'parse and validate WAV header
ValidateWAV:
DIM buffer(BUFFERSIZE / 2 - 1) AS INTEGER

OPEN filename$ FOR BINARY AS #1
IF LOF(1) = 0 THEN
    CLOSE
    PRINT "ERROR: Cannot open file or file is empty"
    END
END IF

GET #1, , headerStr
CLOSE

'copy header string to integer array
hdrSegment& = VARSEG(wavHeader(0))
IF hdrSegment& < 0 THEN hdrSegment& = hdrSegment& + 65536
DEF SEG = hdrSegment&
FOR i% = 0 TO 43
    POKE i%, ASC(MID$(headerStr, i% + 1, 1))
NEXT
DEF SEG

'validate WAV format
IF UCASE$(LEFT$(headerStr, 4)) <> "RIFF" THEN PRINT "ERROR: Not a valid RIFF file": END
IF UCASE$(MID$(headerStr, 9, 4)) <> "WAVE" THEN PRINT "ERROR: Not a valid WAV file": END
IF UCASE$(MID$(headerStr, 37, 4)) <> "DATA" THEN PRINT "ERROR: DATA chunk not found": END
IF wavHeader(10) <> 1 THEN PRINT "ERROR: Only PCM format supported": END

'extract sample rate (handle signed overflow)
sampleRate = wavHeader(12)
IF sampleRate < 0 THEN sampleRate = sampleRate + 65536
sampleRate = sampleRate + wavHeader(13) * 65536

'determine audio mode: 0=8bit mono, 1=8bit stereo, 2=16bit mono, 3=16bit stereo
IF wavHeader(11) = 1 THEN
    IF wavHeader(17) = 8 THEN audioMode = 0 ELSE audioMode = 2
ELSE
    IF wavHeader(17) = 8 THEN audioMode = 1 ELSE audioMode = 3
END IF

'extract data length (handle signed overflow)
dataLength = wavHeader(20)
IF dataLength < 0 THEN dataLength = dataLength + 65536
dataLength = dataLength + wavHeader(21) * 65536

'display WAV info
PRINT "WAV file: "; filename$
PRINT "data size: "; LTRIM$(STR$(dataLength)); " bytes"
PRINT "sample rate: "; LTRIM$(STR$(sampleRate)); " Hz"
playtime# = dataLength / sampleRate / wavHeader(16)
PRINT USING "duration: ##.## seconds"; playtime#
RETURN


'build x86 assembly interrupt service routine
BuildISR:
DIM filenameStr(0) AS STRING * 256
filenameStr(0) = filename$ + CHR$(0)

numBuffers% = dataLength \ BUFFERSIZE
remainder% = dataLength MOD BUFFERSIZE

asmSegment& = VARSEG(asmCode(0))
IF asmSegment& < 0 THEN asmSegment& = asmSegment& + 65536

bufferSegment% = VARSEG(buffer(0))
fileSegment% = VARSEG(filenameStr(0))
timerDivisor = 1193180 \ sampleRate

'save original INT 1Ch vector
DEF SEG = 0
origVectorOfs% = VAL("&H" + HEX$(PEEK(&H71)) + RIGHT$("0" + HEX$(PEEK(&H70)), 2))
origVectorSeg% = VAL("&H" + HEX$(PEEK(&H73)) + RIGHT$("0" + HEX$(PEEK(&H72)), 2))
DEF SEG

'ISR data header (offsets for assembly access)
asmCode(0) = bufferSegment%:  oBufferSeg$ = "00 00 "   'buffer segment
asmCode(1) = BUFFERSIZE:      oBufferLen$ = "02 00 "   'buffer length
asmCode(2) = 0:               oBytesPlayed$ = "04 00 " 'bytes played
asmCode(3) = numBuffers%:     oNumBuffers$ = "06 00 "  'number of buffers
asmCode(4) = remainder%:      oRemainder$ = "08 00 "   'final buffer size
asmCode(5) = fileSegment%:    oFileSeg$ = "0a 00 "     'filename segment
asmCode(6) = 0:               oFileHandle$ = "0c 00 "  'file handle
asmCode(7) = 1:               oNeedRead$ = "0e 00 "    '1=need to read buffer
asmCode(8) = audioMode:       oAudioMode$ = "10 00 "   'audio format mode
asmCode(9) = origVectorOfs%:  oOrigVecOfs$ = "12 00 "  'original vector offset
asmCode(10) = origVectorSeg%: oOrigVecSeg$ = "14 00 "  'original vector segment
asmCode(11) = timerDivisor:   oTimerDiv$ = "16 00 "    'PIT divisor for sample rate

'x86 assembly code
byteOffset = 24  'header is 24 bytes

'save registers
p$ = "9c 50 53 51 52 1e "                'pushf, push ax,bx,cx,dx,ds
p$ = p$ + "0e 1f "                       'push cs, pop ds

'check for keypress (exit condition)
p$ = p$ + "b4 01 cd 16 "                 'mov ah,1; int 16h
p$ = p$ + "0f 85 e4 00 "                 'jnz cleanup

'check if buffer needs loading
p$ = p$ + "83 3e " + oNeedRead$ + "00 "  'cmp [needRead],0
p$ = p$ + "74 51 "                       'jz playSample

'check if file already open
p$ = p$ + "83 3e " + oFileHandle$ + "00 " 'cmp [fileHandle],0
p$ = p$ + "75 32 "                        'jnz readBuffer

'first-time initialization: set timer
p$ = p$ + "fa "                          'cli
p$ = p$ + "b0 36 "                       'mov al,36h (mode 3, binary)
p$ = p$ + "e6 43 "                       'out 43h,al (PIT control)
p$ = p$ + "a1 " + oTimerDiv$             'mov ax,[timerDivisor]
p$ = p$ + "e6 40 "                       'out 40h,al (low byte)
p$ = p$ + "88 e0 "                       'mov al,ah
p$ = p$ + "e6 40 "                       'out 40h,al (high byte)
p$ = p$ + "fb "                          'sti

'open WAV file
p$ = p$ + "8e 1e " + oFileSeg$           'mov ds,[fileSegment]
p$ = p$ + "31 d2 "                       'xor dx,dx (offset=0)
p$ = p$ + "b8 00 3d "                    'mov ax,3d00h (open read-only)
p$ = p$ + "cd 21 "                       'int 21h
p$ = p$ + "0e 1f "                       'push cs, pop ds
p$ = p$ + "a3 " + oFileHandle$           'mov [fileHandle],ax

'skip WAV header (44 bytes)
p$ = p$ + "b8 00 42 "                    'mov ax,4200h (seek from start)
p$ = p$ + "8b 1e " + oFileHandle$        'mov bx,[fileHandle]
p$ = p$ + "31 c9 "                       'xor cx,cx
p$ = p$ + "ba 2c 00 "                    'mov dx,2ch (44 decimal)
p$ = p$ + "cd 21 "                       'int 21h
p$ = p$ + "e9 c5 00 "                    'jmp continue

'readBuffer: load next chunk from file
p$ = p$ + "0e 1f "                        'push cs, pop ds
p$ = p$ + "c7 06 " + oNeedRead$ + "00 00 " 'mov [needRead],0
p$ = p$ + "b4 3f "                        'mov ah,3fh (read file)
p$ = p$ + "8b 1e " + oFileHandle$         'mov bx,[fileHandle]
p$ = p$ + "8b 0e " + oBufferLen$          'mov cx,[bufferLength]
p$ = p$ + "8e 1e " + oBufferSeg$          'mov ds,[bufferSegment]
p$ = p$ + "31 d2 "                        'xor dx,dx (offset=0)
p$ = p$ + "cd 21 "                        'int 21h

'playSample: output current sample to speaker
p$ = p$ + "2e 8e 1e " + oBufferSeg$       'mov ds,cs:[bufferSegment]
p$ = p$ + "2e 8b 1e " + oBytesPlayed$     'mov bx,cs:[bytesPlayed]
p$ = p$ + "8b 4f 02 "                     'mov cx,[bx+2] (read 4 bytes ahead)
p$ = p$ + "8b 1f "                        'mov bx,[bx]
p$ = p$ + "0e 1f "                        'push cs, pop ds

'select conversion based on audio mode
p$ = p$ + "a0 " + oAudioMode$             'mov al,[audioMode]
p$ = p$ + "3c 00 "                        'cmp al,0
p$ = p$ + "74 2a "                        'jz mode8mono
p$ = p$ + "3c 01 "                        'cmp al,1
p$ = p$ + "74 1a "                        'jz mode8stereo
p$ = p$ + "3c 02 "                        'cmp al,2
p$ = p$ + "74 0c "                        'jz mode16mono

'mode16stereo: 16-bit stereo -> 1-bit
p$ = p$ + "09 cb "                        'or bx,cx (combine L+R)
p$ = p$ + "c1 eb 0f "                     'shr bx,15 (get sign bit)
p$ = p$ + "83 06 " + oBytesPlayed$ + "04 " 'add [bytesPlayed],4
p$ = p$ + "eb 1e "                        'jmp outputSpeaker

'mode16mono: 16-bit mono -> 1-bit
p$ = p$ + "c1 eb 0f "                     'shr bx,15 (get sign bit)
p$ = p$ + "83 06 " + oBytesPlayed$ + "02 " 'add [bytesPlayed],2
p$ = p$ + "eb 14 "                        'jmp outputSpeaker

'mode8stereo: 8-bit stereo -> 1-bit
p$ = p$ + "08 fb "                        'or bl,bh (combine L+R)
p$ = p$ + "c0 eb 07 "                     'shr bl,7 (get MSB)
p$ = p$ + "83 06 " + oBytesPlayed$ + "02 " 'add [bytesPlayed],2
p$ = p$ + "eb 08 "                        'jmp outputSpeaker

'mode8mono: 8-bit mono -> 1-bit
p$ = p$ + "c0 eb 07 "                     'shr bl,7 (get MSB)
p$ = p$ + "83 06 " + oBytesPlayed$ + "01 " 'add [bytesPlayed],1

'outputSpeaker: toggle speaker based on sample
p$ = p$ + "e4 61 "                        'in al,61h (read port B)
p$ = p$ + "80 fb 01 "                     'cmp bl,1
p$ = p$ + "73 04 "                        'jae speakerOff
p$ = p$ + "0c 02 "                        'or al,02h (speaker on)
p$ = p$ + "eb 02 "                        'jmp writeSpeaker
p$ = p$ + "24 fd "                        'and al,fdh (speaker off)
p$ = p$ + "e6 61 "                        'out 61h,al

'check if buffer exhausted
p$ = p$ + "a1 " + oBytesPlayed$            'mov ax,[bytesPlayed]
p$ = p$ + "3b 06 " + oBufferLen$           'cmp ax,[bufferLength]
p$ = p$ + "72 49 "                         'jb continue
p$ = p$ + "c7 06 " + oNeedRead$ + "01 00 " 'mov [needRead],1
p$ = p$ + "c7 06 " + oBytesPlayed$ + "00 00 " 'mov [bytesPlayed],0
p$ = p$ + "ff 0e " + oNumBuffers$          'dec [numBuffers]
p$ = p$ + "83 3e " + oNumBuffers$ + "00 "  'cmp [numBuffers],0
p$ = p$ + "7c 13 "                         'jl cleanup
p$ = p$ + "77 30 "                         'ja continue
p$ = p$ + "83 3e " + oRemainder$ + "00 "   'cmp [remainder],0
p$ = p$ + "74 0a "                         'jz cleanup
p$ = p$ + "ff 36 " + oRemainder$           'push [remainder]
p$ = p$ + "8f 06 " + oBufferLen$           'pop [bufferLength]
p$ = p$ + "eb 1f "                         'jmp continue

'cleanup: close file and restore system
p$ = p$ + "8b 1e " + oFileHandle$          'mov bx,[fileHandle]
p$ = p$ + "b4 3e "                         'mov ah,3eh (close file)
p$ = p$ + "cd 21 "                         'int 21h

'restore PIT to default (18.2 Hz)
p$ = p$ + "fa "                            'cli
p$ = p$ + "b0 16 "                         'mov al,16h
p$ = p$ + "e6 43 "                         'out 43h,al
p$ = p$ + "b0 00 "                         'mov al,0
p$ = p$ + "e6 40 "                         'out 40h,al

'restore original INT 1Ch vector
p$ = p$ + "8b 16 " + oOrigVecOfs$          'mov dx,[origVectorOffset]
p$ = p$ + "8e 1e " + oOrigVecSeg$          'mov ds,[origVectorSegment]
p$ = p$ + "b8 1c 25 "                      'mov ax,251ch (set vector)
p$ = p$ + "cd 21 "                         'int 21h
p$ = p$ + "fb "                            'sti

'continue: restore registers and return
p$ = p$ + "1f 5a 59 5b 58 9d "             'pop ds,dx,cx,bx,ax,popf
p$ = p$ + "cf "                            'iret

'convert hex string to bytes in asmCode array
DEF SEG = asmSegment&
FOR i% = 1 TO LEN(p$) STEP 3
    POKE byteOffset, VAL("&h" + MID$(p$, i%, 2))
    byteOffset = byteOffset + 1
NEXT
DEF SEG
RETURN


'install ISR at INT 1Ch vector
InstallISR:
isrSegment% = VARSEG(asmCode(0))
DEF SEG = 0
POKE &H70, 24                              'offset = 24 (skip data header)
POKE &H71, 0
POKE &H72, isrSegment% AND &HFF            'segment low byte
POKE &H73, (isrSegment% AND &HFF00) / 256  'segment high byte
DEF SEG
RETURN

'functions

FUNCTION ToUnsigned& (signedint%)
    IF signedint% < 0 THEN
        ToUnsigned& = CLNG(signedint% + 65535.99999999991#)
    ELSE
        ToUnsigned& = CLNG(signedint%)
    END IF
END FUNCTION

