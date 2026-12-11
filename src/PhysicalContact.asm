; Windows x64. The validated engine call keeps its HitData argument in R13.
; Pass a fifth argument to the C++ observer with normal unwind information.
EXTERN PartyObservePhysical:PROC
PUBLIC PartyPhysicalEntry
PUBLIC PartyPhysicalEntrySE
.code
PartyPhysicalEntry PROC FRAME
    sub rsp, 28h
    .allocstack 28h
    .endprolog
    mov [rsp+20h], r13
    call PartyObservePhysical
    add rsp, 28h
    ret
PartyPhysicalEntry ENDP
; In the 1.5.97 handler R15, rather than R13, carries HitData across the call.
PartyPhysicalEntrySE PROC FRAME
    sub rsp, 28h
    .allocstack 28h
    .endprolog
    mov [rsp+20h], r15
    call PartyObservePhysical
    add rsp, 28h
    ret
PartyPhysicalEntrySE ENDP
END
