; Windows x64. Preserve the caller's arguments in its four home slots.
; The decision routine receives the cell through the ordinary second parameter.
; The verified engine entry tests for a null cell and returns in that case.
EXTERN ThresholdProtectCell:PROC
EXTERN ThresholdResumeCell:QWORD
PUBLIC ThresholdCellEntry
.code
ThresholdCellEntry PROC FRAME
    sub rsp, 28h
    .allocstack 28h
    .endprolog
    mov qword ptr [rsp+30h], rcx
    mov qword ptr [rsp+38h], rdx
    mov qword ptr [rsp+40h], r8
    mov qword ptr [rsp+48h], r9
    call ThresholdProtectCell
    test al, al
    jnz retained
    mov rcx, qword ptr [rsp+30h]
    mov rdx, qword ptr [rsp+38h]
    mov r8, qword ptr [rsp+40h]
    mov r9, qword ptr [rsp+48h]
    add rsp, 28h
    jmp qword ptr [ThresholdResumeCell]
retained:
    add rsp, 28h
    ret
ThresholdCellEntry ENDP
END
