;------------------------------------------------------------------------------
;*
;* Reconstructed from the published GCE TDX firmware (no vendor source).
;* SPDX-License-Identifier: BSD-2-Clause-Patent
;*
;------------------------------------------------------------------------------

DEFAULT REL
SECTION .text

%macro tdcall 0
    db 0x66,0x0f,0x01,0xcc
%endmacro

%macro tdcall_push_regs 0
    push rbp
    mov  rbp, rsp
    push r15
    push r14
    push r13
    push r12
    push rbx
    push rsi
    push rdi
%endmacro

%macro tdcall_pop_regs 0
    pop rdi
    pop rsi
    pop rbx
    pop r12
    pop r13
    pop r14
    pop r15
    pop rbp
%endmacro

%define number_of_regs_pushed 8
%define number_of_parameters  4

%define first_variable_on_stack_offset \
  ((number_of_regs_pushed * 8) + (number_of_parameters * 8) + 8)
%define second_variable_on_stack_offset \
  ((first_variable_on_stack_offset) + 8)

;------------------------------------------------------------------------------
; Reconstructed (GCE): the TDG.VP.VMCALL transport that PvUefiStreamOut/In use.
; Shuffles the Microsoft x64 args into the GHCI registers (R11-R15), exposes
; them with the 0xFFFFFFCC register mask, zeroes the other GPRs before the
; tdcall and scrubs all GPRs after it, and -- when a Results pointer is passed
; and the call succeeded -- returns the VMM's R11 output through it. The xmm
; file is never touched, so a caller that has just loaded xmm0-15 reaches the
; tdcall with them intact. Name is ours. It is a separate translation unit from
; TdCall.nasm so it is linked (adjacent to TdCallGce) only into modules that
; reference it, leaving TdCall-only modules byte-identical. See PATCHES.md.
;
;  UINT64
;  EFIAPI
;  TdVmCallStreamGce (
;    UINT64  Selector,   // Rcx -> R11
;    UINT64  ByteCount,  // Rdx -> R12
;    UINT64  Direction,  // R8  -> R13
;    UINT64  Port,       // R9  -> R14
;    UINT64  Arg5,       // [rsp + first]  -> R15
;    VOID    *Results    // [rsp + second]
;    )
;------------------------------------------------------------------------------
global ASM_PFX(TdVmCallStreamGce)
ASM_PFX(TdVmCallStreamGce):
       tdcall_push_regs

       mov r11, rcx
       mov r12, rdx
       mov r13, r8
       mov r14, r9
       mov r15, [rsp + first_variable_on_stack_offset]

       mov eax, 0
       xor rcx, rcx
       mov ecx, 0xFFFFFFCC
       xor r10d, r10d
       xor ebx, ebx
       xor esi, esi
       xor edi, edi
       xor edx, edx
       xor ebp, ebp
       xor r8d, r8d
       xor r9d, r9d

       tdcall

       test rax, rax
       jnz .exit
       mov rax, r10
       mov r9, [rsp + second_variable_on_stack_offset]
       test r9, r9
       jz .exit
       test rax, rax
       jnz .exit
       mov [r9], r11

.exit:
       xor ebx, ebx
       xor esi, esi
       xor edi, edi
       xor ecx, ecx
       xor edx, edx
       xor r8d, r8d
       xor r9d, r9d
       xor r10d, r10d
       xor r11d, r11d
       tdcall_pop_regs
       ret
