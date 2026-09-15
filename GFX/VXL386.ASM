; VXL386.ASM - voxel terrain kernel
;
; USE16 far cdecl entry for 16-bit C. After PUSH BP, SS:[BP+6] holds the frame
; offset and SS:[BP+8] its segment. RETF pops the return address; the caller
; removes the four argument bytes. BX/SI/DI/BP/DS/ES are preserved as 16-bit
; values. EAX/ECX/EDX, upper EBX/EBP halves and arithmetic flags are clobbered.
; DF is clear on return. FS/GS already contain unreal-mode height/color
; mappings; this module must never reload (including POP) either register.
; Requires 386+ native real mode, locked XMS maps, and A20 enabled by VXL.C.
; The code segment must be writable: per-frame/slice patching and CS-local
; state make this entry non-reentrant. Interrupt code must not reload FS/GS.
; The y-buffer remains at frame offset 64. Compact 20-byte camera-relative
; slice records follow it at offset 384 in the same canonical DS segment.

.386

VXL386_TEXT SEGMENT PARA PUBLIC USE16 'CODE'
ASSUME CS:VXL386_TEXT, DS:NOTHING, ES:NOTHING, SS:NOTHING

; Packed vxl386_frame_t offsets. Keep these synchronized with VXL.C;
; VXL.C checks every F_*/R_* field offset and the record/frame sizes.
; Both structures use little-endian 16-bit int and 32-bit long fields.
F_TARGET_OFFSET        EQU 0
F_TARGET_SEGMENT       EQU 2
F_SLICE_COUNT          EQU 28
F_COLUMN_COUNT         EQU 30
F_MAP_MASK             EQU 32
F_MAP_SHIFT            EQU 34
F_VIEWPORT_HEIGHT      EQU 36
F_RENDER_STRIDE        EQU 38
F_COLUMN_STEP          EQU 40
F_SPAN_WIDTH           EQU 42
F_CAMERA_Z             EQU 44
F_HORIZON_Y            EQU 46
F_CAMERA_BASE_X        EQU 48
F_CAMERA_BASE_Y        EQU 52
F_HEIGHTMAP_MAX        EQU 56
F_Y_BUFFER             EQU 64
F_SLICE_RECORDS        EQU 384

R_Z                    EQU 0
R_INVERSE_Z            EQU 2
R_STEP_X               EQU 4
R_STEP_Y               EQU 8
R_RELATIVE_ORIGIN_X    EQU 12
R_RELATIVE_ORIGIN_Y    EQU 16
R_SIZE                 EQU 20

VXL_YMAX_RESCAN        EQU 32   ; slices between exact y-buffer max rescans

PUBLIC _vxl386_render_terrain

; Kernel-owned state kept in the code segment so the loops never need a
; descriptor base register. Read/written outside the column loops only,
; except VX_ACTIVE (decrement site) and the window vars (edge-death events).
VX_RECORD_OFF   dw 0            ; next compact record (DS offset)
VX_RECORD_END   dw 0            ; one past the last record
VX_ACTIVE       dw 0            ; columns not yet occluded to row 0
VX_WIN_SI       dw 0            ; y-buffer DS offset of first live column
VX_WIN_END      dw 0            ; y-buffer DS offset one past last live column
VX_WIN_DI       dw 0            ; ES output offset of the first live column
VX_WIN_START    dw 0            ; index of the first live column
VX_COLSTEP      dw 0            ; output bytes per column (for window math)
VX_ENTRY        dw 0            ; selected column loop entry offset
VX_YMAX         db 0            ; conservative max over the live y-buffer
VX_YMAX_TICK    db 0            ; rescan countdown

_vxl386_render_terrain PROC FAR
        push    bp
        mov     bp, sp
        push    ds
        push    es
        push    bx
        push    si
        push    di

        ; Far cdecl frame pointer is at SS:[BP+6] (offset) and [BP+8]
        ; (segment). BP is the descriptor base for the setup only, the
        ; slice and column loops never use it.
        lds     si, DWORD PTR ss:[bp+6]
        mov     bp, si
        cld

        ; ---- validation ----------------------------------------------------
        mov     ax, WORD PTR ds:[bp+F_COLUMN_COUNT]
        mov     WORD PTR cs:VX_ACTIVE, ax
        or      ax, ax
        jz      NEAR PTR vxl386_done
        cmp     ax, 320
        ja      NEAR PTR vxl386_done
        cmp     WORD PTR ds:[bp+F_SLICE_COUNT], 0
        je      NEAR PTR vxl386_done
        ; the hot paths strength-reduce y*320, reject other strides
        cmp     WORD PTR ds:[bp+F_RENDER_STRIDE], 320
        jne     NEAR PTR vxl386_done

        ; ---- record range --------------------------------------------------
        mov     ax, bp
        add     ax, F_SLICE_RECORDS
        mov     WORD PTR cs:VX_RECORD_OFF, ax
        mov     cx, WORD PTR ds:[bp+F_SLICE_COUNT]
        mov     bx, ax
        mov     ax, R_SIZE
        mul     cx                      ; AX = count * 20 (fits: 593*20)
        add     ax, bx
        mov     WORD PTR cs:VX_RECORD_END, ax

        ; ---- y-buffer init (REP STOSD) -------------------------------------
        ; Every rendered column starts at viewport_height. Rounding the
        ; dword count up writes at most 3 bytes into the unused tail of the
        ; 320-byte y-buffer, which nothing reads.
        push    ds
        pop     es
        mov     ax, WORD PTR ds:[bp+F_VIEWPORT_HEIGHT]
        mov     ah, al
        mov     bx, ax
        db      66h, 0C1h, 0E0h, 10h    ; shl eax, 16
        mov     ax, bx                  ; EAX = value replicated x4
        lea     di, [bp+F_Y_BUFFER]
        mov     cx, WORD PTR ds:[bp+F_COLUMN_COUNT]
        add     cx, 3
        shr     cx, 2
        db      66h, 0F3h, 0ABh         ; rep stosd

        ; ---- window / ymax init --------------------------------------------
        lea     ax, [bp+F_Y_BUFFER]
        mov     WORD PTR cs:VX_WIN_SI, ax
        add     ax, WORD PTR ds:[bp+F_COLUMN_COUNT]
        mov     WORD PTR cs:VX_WIN_END, ax
        mov     WORD PTR cs:VXP_A_YEND, ax
        mov     WORD PTR cs:VXP_A_YEND2, ax
        mov     WORD PTR cs:VXP_B_YEND, ax
        mov     WORD PTR cs:VXP_B_YEND2, ax
        mov     WORD PTR cs:VX_WIN_START, 0
        mov     ax, WORD PTR ds:[bp+F_TARGET_OFFSET]
        mov     WORD PTR cs:VX_WIN_DI, ax
        mov     ax, WORD PTR ds:[bp+F_COLUMN_STEP]
        mov     WORD PTR cs:VX_COLSTEP, ax
        mov     ax, WORD PTR ds:[bp+F_VIEWPORT_HEIGHT]
        mov     BYTE PTR cs:VX_YMAX, al
        mov     BYTE PTR cs:VX_YMAX_TICK, VXL_YMAX_RESCAN

        ; ---- per-frame immediate patching -----------------------------------
        ; every value below is loop-invariant for the whole call

        ; map X mask (imm16, both loops)
        mov     ax, WORD PTR ds:[bp+F_MAP_MASK]
        mov     WORD PTR cs:VXP_A_MASKX, ax
        mov     WORD PTR cs:VXP_B_MASKX, ax

        ; folded Y mask: (mask << 16) as an AND imm32, both loops
        movzx   eax, WORD PTR ds:[bp+F_MAP_MASK]
        db      66h, 0C1h, 0E0h, 10h    ; shl eax, 16
        mov     DWORD PTR cs:VXP_A_MASKY, eax
        mov     DWORD PTR cs:VXP_B_MASKY, eax

        ; folded Y shift: SHR by (16 - map_shift), both loops
        mov     al, 16
        sub     al, BYTE PTR ds:[bp+F_MAP_SHIFT]
        mov     BYTE PTR cs:VXP_A_YSHR, al
        mov     BYTE PTR cs:VXP_B_YSHR, al

        ; camera_z sign-extended as a MOV EBX imm32, both loops
        movsx   eax, WORD PTR ds:[bp+F_CAMERA_Z]
        mov     DWORD PTR cs:VXP_A_CAMZ, eax
        mov     DWORD PTR cs:VXP_B_CAMZ, eax

        ; horizon (imm16 in the sample paths, imm32 in the wrap guard)
        mov     ax, WORD PTR ds:[bp+F_HORIZON_Y]
        mov     WORD PTR cs:VXP_A_HORIZON, ax
        mov     WORD PTR cs:VXP_B_HORIZON, ax
        mov     WORD PTR cs:VXP_MY_HORIZON, ax
        movzx   eax, WORD PTR ds:[bp+F_HORIZON_Y]
        mov     DWORD PTR cs:VXP_G_HORIZON, eax

        ; slice-setup immediates: camera_z, camera_z - heightmap_max,
        ; viewport height, and the TH dividend (vph - horizon) << 8
        mov     ax, WORD PTR ds:[bp+F_CAMERA_Z]
        mov     WORD PTR cs:VXP_G_CAMZ, ax
        mov     WORD PTR cs:VXP_TH_CAMZ, ax
        sub     ax, WORD PTR ds:[bp+F_HEIGHTMAP_MAX]
        mov     WORD PTR cs:VXP_CZHM, ax
        mov     ax, WORD PTR ds:[bp+F_VIEWPORT_HEIGHT]
        mov     WORD PTR cs:VXP_VPH_S, ax
        sub     ax, WORD PTR ds:[bp+F_HORIZON_Y]    ; >= 1 (horizon clamped)
        mov     WORD PTR cs:VXP_KDIV+1, ax          ; value << 8, zero-extended
        mov     BYTE PTR cs:VXP_KDIV, 0
        mov     BYTE PTR cs:VXP_KDIV+3, 0

        ; column step as sign-extended imm8 (1 or 2), all four step blocks
        mov     al, BYTE PTR ds:[bp+F_COLUMN_STEP]
        mov     BYTE PTR cs:VXP_A_COLSTEP, al
        mov     BYTE PTR cs:VXP_A_COLSTEP2, al
        mov     BYTE PTR cs:VXP_B_COLSTEP, al
        mov     BYTE PTR cs:VXP_B_COLSTEP2, al

        ; span store width: 89h = word (doubled pixels), 88h = byte
        mov     al, 89h
        cmp     WORD PTR ds:[bp+F_SPAN_WIDTH], 2
        je      SHORT vxl386_span_op_ready
        mov     al, 88h
vxl386_span_op_ready:
        mov     BYTE PTR cs:VXP_A_SPANOP_MORE, al
        mov     BYTE PTR cs:VXP_A_SPANOP_LAST, al
        mov     BYTE PTR cs:VXP_B_SPANOP_MORE, al
        mov     BYTE PTR cs:VXP_B_SPANOP_LAST, al

        ; per-frame camera base for the camera-relative record origins
        mov     eax, DWORD PTR ds:[bp+F_CAMERA_BASE_X]
        mov     DWORD PTR cs:VXP_CAMERA_BASE_X, eax
        mov     eax, DWORD PTR ds:[bp+F_CAMERA_BASE_Y]
        mov     DWORD PTR cs:VXP_CAMERA_BASE_Y, eax

        ; ---- guard hoist ----------------------------------------------------
        ; inverse_z is maximal on the first record (z ascends), so if the
        ; height-zero endpoint cannot wrap signed 16-bit screen space there,
        ; it cannot wrap on any slice and the per-slice guard is skipped.
        mov     al, 0                   ; disp 0 = run the guard
        mov     cx, WORD PTR ds:[bp+F_CAMERA_Z]
        test    cx, cx
        js      SHORT vxl386_guard_set  ; negative camera_z: keep the guard
        mov     di, WORD PTR cs:VX_RECORD_OFF
        movzx   ecx, WORD PTR ds:[di+R_INVERSE_Z]
        movzx   eax, WORD PTR ds:[bp+F_CAMERA_Z]
        imul    eax, ecx
        shr     eax, 8
        movzx   ebx, WORD PTR ds:[bp+F_HORIZON_Y]
        add     eax, ebx
        mov     bl, 0                   ; disp 0 = run the guard
        cmp     eax, 32767
        jg      SHORT vxl386_guard_from_bl
        mov     bl, vxl386_guard_end - vxl386_guard_start
vxl386_guard_from_bl:
        mov     al, bl
vxl386_guard_set:
        mov     BYTE PTR cs:VXP_GUARD_DISP, al

        ; records share DS with the frame, so ES can stay on the render
        ; target for every slice and column of the call
        mov     ax, WORD PTR ds:[bp+F_TARGET_SEGMENT]
        mov     es, ax

        ; the taken jump empties the prefetch queue before any patched byte
        ; can execute
        jmp     vxl386_slice_loop

; -----------------------------------------------------------------------------
; Column death: y_buffer[SI] was just written to zero. Maintains VX_ACTIVE
; (frame exit on full occlusion) and shrinks the live window when the dead
; column is at an edge. Called from both loops' span paths.
; Must preserve EAX/EDX (ray origins), SI/DI (cursors) and CL (span length),
; BP is dead at both call sites, BX/CH are dead (rewritten right after).
; -----------------------------------------------------------------------------
vxl386_column_died PROC NEAR
        dec     WORD PTR cs:VX_ACTIVE
        jz      SHORT vxl386_died_frame_done
        cmp     si, WORD PTR cs:VX_WIN_SI
        je      SHORT vxl386_died_start
        mov     bp, WORD PTR cs:VX_WIN_END
        dec     bp
        cmp     si, bp
        je      SHORT vxl386_died_end
        ret

vxl386_died_start:
        ; advance the window start past the zero run (a live column exists,
        ; otherwise VX_ACTIVE would have hit zero above)
        mov     bp, si
vxl386_died_start_scan:
        inc     bp
        cmp     BYTE PTR ds:[bp], 0
        je      SHORT vxl386_died_start_scan
        push    cx
        mov     cx, bp
        sub     cx, WORD PTR cs:VX_WIN_SI       ; columns dropped
        add     WORD PTR cs:VX_WIN_START, cx
        mov     WORD PTR cs:VX_WIN_SI, bp
        cmp     WORD PTR cs:VX_COLSTEP, 2
        jne     SHORT vxl386_died_start_step1
        shl     cx, 1
vxl386_died_start_step1:
        add     WORD PTR cs:VX_WIN_DI, cx
        pop     cx
        ret

vxl386_died_end:
        ; retract the window end across the zero run and republish the
        ; column-loop bound. A stale (larger) bound mid-slice is harmless.
        mov     bp, si
vxl386_died_end_scan:
        cmp     BYTE PTR ds:[bp-1], 0
        jne     SHORT vxl386_died_end_done
        dec     bp
        cmp     bp, WORD PTR cs:VX_WIN_SI
        ja      SHORT vxl386_died_end_scan
vxl386_died_end_done:
        mov     WORD PTR cs:VX_WIN_END, bp
        mov     WORD PTR cs:VXP_A_YEND, bp
        mov     WORD PTR cs:VXP_A_YEND2, bp
        mov     WORD PTR cs:VXP_B_YEND, bp
        mov     WORD PTR cs:VXP_B_YEND2, bp
        ret

vxl386_died_frame_done:
        pop     bp                      ; discard the near return address
        jmp     NEAR PTR vxl386_done
vxl386_column_died ENDP

; -----------------------------------------------------------------------------
; Slice loop: consume one compact record, compute min_y and the below-viewport
; height threshold TH, skip hopeless slices, select and patch loop A or B,
; seed the origins/cursors, and enter the selected loop.
; -----------------------------------------------------------------------------
vxl386_slice_loop:
        mov     di, WORD PTR cs:VX_RECORD_OFF
        cmp     di, WORD PTR cs:VX_RECORD_END
        jae     NEAR PTR vxl386_done
        add     WORD PTR cs:VX_RECORD_OFF, R_SIZE

        movzx   ecx, WORD PTR ds:[di+R_INVERSE_Z]

        ; signed-wrap guard, frame-patched to disp 0 (run) or its length (skip)
        db      0EBh                    ; jmp short (P: guard disp)
VXP_GUARD_DISP  db 0
vxl386_guard_start:
        db      0BBh                    ; mov bx, imm16 (P: camera z)
VXP_G_CAMZ      dw 0
        test    bx, bx
        js      SHORT vxl386_min_y_zero
        movsx   ebx, bx
        imul    ebx, ecx
        sar     ebx, 8
        db      66h, 81h, 0C3h          ; add ebx, imm32 (P: horizon)
VXP_G_HORIZON   dd 0
        cmp     ebx, 32767
        jg      SHORT vxl386_min_y_zero
vxl386_guard_end:

        ; min_y: the highest point any terrain can reach on this slice
        db      0BBh                    ; mov bx, imm16 (P: camera_z - hmax)
VXP_CZHM        dw 0
        movsx   ebx, bx
        imul    ebx, ecx
        sar     ebx, 8
        db      81h, 0C3h               ; add bx, imm16 (P: horizon)
VXP_MY_HORIZON  dw 0
        test    bx, bx
        js      SHORT vxl386_min_y_zero
        db      81h, 0FBh               ; cmp bx, imm16 (P: viewport height)
VXP_VPH_S       dw 200
        jge     NEAR PTR vxl386_slice_loop      ; whole slice below viewport
        jmp     SHORT vxl386_min_y_ready
vxl386_min_y_zero:
        xor     bx, bx
vxl386_min_y_ready:

        ; ymax skip: if no live column's top can be beaten, skip the slice
        mov     al, BYTE PTR cs:VX_YMAX
        cmp     al, bl
        jbe     NEAR PTR vxl386_slice_loop

        ; periodic exact rescan keeps the bound tight as columns fill
        dec     BYTE PTR cs:VX_YMAX_TICK
        jnz     SHORT vxl386_no_rescan
        push    dx
        mov     bp, WORD PTR cs:VX_WIN_SI
        mov     dx, WORD PTR cs:VX_WIN_END
        xor     ax, ax                  ; AH = running max
vxl386_rescan_next:
        mov     al, BYTE PTR ds:[bp]
        cmp     al, ah
        jbe     SHORT vxl386_rescan_skip
        mov     ah, al
vxl386_rescan_skip:
        inc     bp
        cmp     bp, dx
        jb      SHORT vxl386_rescan_next
        pop     dx
        mov     BYTE PTR cs:VX_YMAX, ah
        mov     BYTE PTR cs:VX_YMAX_TICK, VXL_YMAX_RESCAN
        cmp     ah, bl
        jbe     NEAR PTR vxl386_slice_loop
vxl386_no_rescan:

        ; TH = camera_z - ceil(((vph - horizon) << 8) / inverse_z).
        ; height <= TH <=> the sample projects at/below the viewport bottom.
        test    cx, cx
        jz      SHORT vxl386_select_b   ; inverse_z 0: screen_y == horizon < vph
        db      66h, 0B8h               ; mov eax, imm32 (P: (vph-horizon)<<8)
VXP_KDIV        dd 0
        xor     edx, edx
        div     ecx
        db      0BDh                    ; mov bp, imm16 (P: camera z)
VXP_TH_CAMZ     dw 0
        sub     bp, ax
        test    dx, dx
        jz      SHORT vxl386_th_exact
        dec     bp
vxl386_th_exact:
        test    bp, bp
        js      SHORT vxl386_select_b

        ; ---- select loop A (threshold active) ----
        mov     DWORD PTR cs:VXP_A_INVZ, ecx
        mov     WORD PTR cs:VXP_A_TH, bp
        mov     BYTE PTR cs:VXP_A_MINY, bl
        mov     eax, DWORD PTR ds:[di+R_STEP_X]
        mov     DWORD PTR cs:VXP_A_STEPX, eax
        mov     DWORD PTR cs:VXP_A_STEPX2, eax
        mov     eax, DWORD PTR ds:[di+R_STEP_Y]
        mov     DWORD PTR cs:VXP_A_STEPY, eax
        mov     DWORD PTR cs:VXP_A_STEPY2, eax
        mov     ax, OFFSET vxl386_column_loop_a
        mov     WORD PTR cs:VX_ENTRY, ax
        jmp     SHORT vxl386_origin_setup

        ; ---- select loop B (threshold provably never fires) ----
vxl386_select_b:
        mov     DWORD PTR cs:VXP_B_INVZ, ecx
        mov     BYTE PTR cs:VXP_B_MINY, bl
        mov     eax, DWORD PTR ds:[di+R_STEP_X]
        mov     DWORD PTR cs:VXP_B_STEPX, eax
        mov     DWORD PTR cs:VXP_B_STEPX2, eax
        mov     eax, DWORD PTR ds:[di+R_STEP_Y]
        mov     DWORD PTR cs:VXP_B_STEPY, eax
        mov     DWORD PTR cs:VXP_B_STEPY2, eax
        mov     ax, OFFSET vxl386_column_loop_b
        mov     WORD PTR cs:VX_ENTRY, ax

vxl386_origin_setup:
        ; left-edge origins = camera-relative record origins + camera base
        mov     eax, DWORD PTR ds:[di+R_RELATIVE_ORIGIN_X]
        db      66h, 05h                ; add eax, imm32 (P: camera base x)
VXP_CAMERA_BASE_X dd 0
        mov     edx, DWORD PTR ds:[di+R_RELATIVE_ORIGIN_Y]
        db      66h, 81h, 0C2h          ; add edx, imm32 (P: camera base y)
VXP_CAMERA_BASE_Y dd 0

        ; advance the origins over the trimmed left window (exact multiply)
        mov     cx, WORD PTR cs:VX_WIN_START
        jcxz    vxl386_win_seeded
        movzx   ecx, cx
        mov     ebx, DWORD PTR ds:[di+R_STEP_X]
        imul    ebx, ecx
        add     eax, ebx
        mov     ebx, DWORD PTR ds:[di+R_STEP_Y]
        imul    ebx, ecx
        add     edx, ebx
vxl386_win_seeded:
        mov     si, WORD PTR cs:VX_WIN_SI
        mov     di, WORD PTR cs:VX_WIN_DI

        ; taken indirect jump: prefetch queue is empty before the freshly
        ; patched loop runs
        jmp     WORD PTR cs:VX_ENTRY

; -----------------------------------------------------------------------------
; Column loop A: below-viewport height threshold active. Values marked (P)
; are patched immediates. The old per-sample viewport compare is absent:
; height > TH proves screen_y < viewport_height.
; -----------------------------------------------------------------------------
ALIGN 4
vxl386_column_loop_a:
        ; skip when even the map's maximum height cannot rise above prev_y
        db      80h, 3Ch                ; cmp byte ptr ds:[si], imm8
VXP_A_MINY      db 0
        jbe     SHORT vxl386_a_step

        ; EBP = (((origin_y >> 16) & mask) << shift) + ((origin_x >> 16) & mask)
        ; via the folded form ((origin_y & (mask<<16)) >> (16-shift)) + ...
        mov     ebp, edx
        db      66h, 81h, 0E5h          ; and ebp, imm32 (P: mask << 16)
VXP_A_MASKY     dd 03FF0000h
        db      66h, 0C1h, 0EDh         ; shr ebp, imm8 (P: 16 - map shift)
VXP_A_YSHR      db 6
        mov     ecx, eax
        shr     ecx, 16
        db      81h, 0E1h               ; and cx, imm16 (P: map mask)
VXP_A_MASKX     dw 1023
        add     ebp, ecx

        ; height sample, color is deferred until the span is known visible
        db      64h, 67h, 8Ah, 4Dh, 00h ; mov cl, fs:[ebp]
        xor     ch, ch

        ; below-viewport rejection on raw height, before any projection
        db      81h, 0F9h               ; cmp cx, imm16 (P: TH)
VXP_A_TH        dw 0
        jbe     SHORT vxl386_a_step

        ; screen_y = ((camera_z - height) * inverse_z >> 8) + horizon
        db      66h, 0BBh               ; mov ebx, imm32 (P: sext camera z)
VXP_A_CAMZ      dd 0
        sub     ebx, ecx
        db      66h, 69h, 0DBh          ; imul ebx, ebx, imm32 (P: 1/z)
VXP_A_INVZ      dd 1
        sar     ebx, 8
        db      81h, 0C3h               ; add bx, imm16 (P: horizon)
VXP_A_HORIZON   dw 0

        test    bx, bx
        js      SHORT vxl386_a_clamped
        mov     cl, BYTE PTR ds:[si]    ; prev_y (both fit in a byte)
        cmp     bl, cl
        jb      SHORT vxl386_a_span

vxl386_a_step:
        db      66h, 05h                ; add eax, imm32 (P: ray_step_x)
VXP_A_STEPX     dd 0
        db      66h, 81h, 0C2h          ; add edx, imm32 (P: ray_step_y)
VXP_A_STEPY     dd 0
        db      83h, 0C7h               ; add di, imm8 (P: column step)
VXP_A_COLSTEP   db 2
        inc     si
        db      81h, 0FEh               ; cmp si, imm16 (P: window end)
VXP_A_YEND      dw 0
        jb      NEAR PTR vxl386_column_loop_a
        jmp     NEAR PTR vxl386_slice_loop

vxl386_a_clamped:
        xor     bx, bx
        mov     cl, BYTE PTR ds:[si]

        ; ---- visible span: fetch color, update y-buffer, fill ----
vxl386_a_span:
        db      65h, 67h, 8Ah, 6Dh, 00h ; mov ch, gs:[ebp]
        mov     BYTE PTR ds:[si], bl
        sub     cl, bl                  ; CL = span length (>= 1)
        test    bl, bl
        jnz     SHORT vxl386_a_alive
        call    vxl386_column_died
vxl386_a_alive:
        ; span cursor = y*320 + column, without a multiply; BP is free here
        mov     bp, bx
        shl     bp, 2
        add     bp, bx
        shl     bp, 6
        add     bp, di
        mov     bl, ch
        mov     bh, ch
        xor     ch, ch
        dec     cx
        jz      SHORT vxl386_a_span_last
vxl386_a_span_more:
        db      26h                     ; es:
VXP_A_SPANOP_MORE db 89h                ; (P) mov es:[bp+0], bx / bl
        db      5Eh, 00h
        add     bp, 320
        dec     cx
        jnz     SHORT vxl386_a_span_more
vxl386_a_span_last:
        db      26h                     ; es:
VXP_A_SPANOP_LAST db 89h                ; (P) mov es:[bp+0], bx / bl
        db      5Eh, 00h
        ; fall through into a duplicated step block: no taken JMP per span
        db      66h, 05h                ; add eax, imm32 (P: ray_step_x)
VXP_A_STEPX2    dd 0
        db      66h, 81h, 0C2h          ; add edx, imm32 (P: ray_step_y)
VXP_A_STEPY2    dd 0
        db      83h, 0C7h               ; add di, imm8 (P: column step)
VXP_A_COLSTEP2  db 2
        inc     si
        db      81h, 0FEh               ; cmp si, imm16 (P: window end)
VXP_A_YEND2     dw 0
        jb      NEAR PTR vxl386_column_loop_a
        jmp     NEAR PTR vxl386_slice_loop

; -----------------------------------------------------------------------------
; Column loop B: no below-viewport test (TH < 0 proved no sample can project
; at or below the viewport bottom), otherwise identical to loop A.
; -----------------------------------------------------------------------------
ALIGN 4
vxl386_column_loop_b:
        db      80h, 3Ch                ; cmp byte ptr ds:[si], imm8
VXP_B_MINY      db 0
        jbe     SHORT vxl386_b_step

        mov     ebp, edx
        db      66h, 81h, 0E5h          ; and ebp, imm32 (P: mask << 16)
VXP_B_MASKY     dd 03FF0000h
        db      66h, 0C1h, 0EDh         ; shr ebp, imm8 (P: 16 - map shift)
VXP_B_YSHR      db 6
        mov     ecx, eax
        shr     ecx, 16
        db      81h, 0E1h               ; and cx, imm16 (P: map mask)
VXP_B_MASKX     dw 1023
        add     ebp, ecx

        db      64h, 67h, 8Ah, 4Dh, 00h ; mov cl, fs:[ebp]
        xor     ch, ch

        db      66h, 0BBh               ; mov ebx, imm32 (P: sext camera z)
VXP_B_CAMZ      dd 0
        sub     ebx, ecx
        db      66h, 69h, 0DBh          ; imul ebx, ebx, imm32 (P: 1/z)
VXP_B_INVZ      dd 1
        sar     ebx, 8
        db      81h, 0C3h               ; add bx, imm16 (P: horizon)
VXP_B_HORIZON   dw 0

        test    bx, bx
        js      SHORT vxl386_b_clamped
        mov     cl, BYTE PTR ds:[si]
        cmp     bl, cl
        jb      SHORT vxl386_b_span

vxl386_b_step:
        db      66h, 05h                ; add eax, imm32 (P: ray_step_x)
VXP_B_STEPX     dd 0
        db      66h, 81h, 0C2h          ; add edx, imm32 (P: ray_step_y)
VXP_B_STEPY     dd 0
        db      83h, 0C7h               ; add di, imm8 (P: column step)
VXP_B_COLSTEP   db 2
        inc     si
        db      81h, 0FEh               ; cmp si, imm16 (P: window end)
VXP_B_YEND      dw 0
        jb      NEAR PTR vxl386_column_loop_b
        jmp     NEAR PTR vxl386_slice_loop

vxl386_b_clamped:
        xor     bx, bx
        mov     cl, BYTE PTR ds:[si]

vxl386_b_span:
        db      65h, 67h, 8Ah, 6Dh, 00h ; mov ch, gs:[ebp]
        mov     BYTE PTR ds:[si], bl
        sub     cl, bl
        test    bl, bl
        jnz     SHORT vxl386_b_alive
        call    vxl386_column_died
vxl386_b_alive:
        mov     bp, bx
        shl     bp, 2
        add     bp, bx
        shl     bp, 6
        add     bp, di
        mov     bl, ch
        mov     bh, ch
        xor     ch, ch
        dec     cx
        jz      SHORT vxl386_b_span_last
vxl386_b_span_more:
        db      26h                     ; es:
VXP_B_SPANOP_MORE db 89h                ; (P) mov es:[bp+0], bx / bl
        db      5Eh, 00h
        add     bp, 320
        dec     cx
        jnz     SHORT vxl386_b_span_more
vxl386_b_span_last:
        db      26h                     ; es:
VXP_B_SPANOP_LAST db 89h                ; (P) mov es:[bp+0], bx / bl
        db      5Eh, 00h
        db      66h, 05h                ; add eax, imm32 (P: ray_step_x)
VXP_B_STEPX2    dd 0
        db      66h, 81h, 0C2h          ; add edx, imm32 (P: ray_step_y)
VXP_B_STEPY2    dd 0
        db      83h, 0C7h               ; add di, imm8 (P: column step)
VXP_B_COLSTEP2  db 2
        inc     si
        db      81h, 0FEh               ; cmp si, imm16 (P: window end)
VXP_B_YEND2     dw 0
        jb      NEAR PTR vxl386_column_loop_b
        jmp     NEAR PTR vxl386_slice_loop

vxl386_done:
        cld
        pop     di
        pop     si
        pop     bx
        pop     es
        pop     ds
        pop     bp
        retf

_vxl386_render_terrain ENDP

VXL386_TEXT ENDS
END
