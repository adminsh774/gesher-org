// gesher arm64 translator: ABI marshalling thunks between the host (Microsoft
// x64, this DLL's own convention) and the host's System V entry points the
// guest calls. docs/decisions/0047-arm64-translation.md.
//
// The DLL is built with llvm-mingw clang, so its functions use the Microsoft
// x64 ABI. The host functions a guest import resolves to (the bionic shim, the
// JNI proxies, libandroid, EGL/GLES) are System V (ADR 0006/0017). These
// thunks move arguments between the two conventions explicitly, and save what
// one convention preserves and the other does not.

	.intel_syntax noprefix
	.text

// uint64_t gesher_call_host_sysv(HostCall* call);  // rcx = call
//
//   struct HostCall { void* fn;              // +0
//                     const uint64_t* gpr;   // +8:  X0..X5
//                     const uint64_t* xmm;   // +16: V0..V7, 16 bytes each
//                     const uint64_t* stack; // +24: X6, X7, then guest stack args
//                     uint64_t nstack;       // +32: count of `stack`
//                     uint64_t out_xmm0;     // +40: result's xmm0 low 64 bits
//                     uint64_t out_rdx;      // +48: result's rdx
//                     uint64_t out_xmm0_hi;  // +56: result's xmm0 high 64 bits
//                     uint64_t out_xmm1[2]; }// +64: result's xmm1
//
// Calls System V `fn` with X0..X5 in rdi,rsi,rdx,rcx,r8,r9 and all 128 bits of
// V0..V7 in xmm0..xmm7 (a float or double is the low part; a binary128 long
// double or a vector is the whole register in both ABIs), the `stack` words as
// System V stack arguments (System V's 7th and 8th arguments and any further
// ones), and AL = 8 for a variadic callee. Returns rax and stores xmm0, xmm1
// and rdx in the HostCall: System V returns a pair of doubles (a complex
// double, a struct of two) in xmm0 and xmm1, AAPCS64 in d0 and d1.
//
// Microsoft x64 preserves rsi, rdi and xmm6..xmm15 across a call; System V
// does not, so they are saved here (dynarmic's generated code keeps guest
// state in xmm6..xmm15 across the callbacks that end up here).
	.globl gesher_call_host_sysv
	.p2align 4
	.seh_proc gesher_call_host_sysv
gesher_call_host_sysv:
	push rbp
	.seh_pushreg rbp
	push rbx
	.seh_pushreg rbx
	push rsi
	.seh_pushreg rsi
	push rdi
	.seh_pushreg rdi
	sub  rsp, 168                    // xmm6..xmm15 (160) + 8: rsp 16-aligned
	.seh_stackalloc 168
	// Keep the same RBP value, but establish it after the fixed allocation.
	// Unwind save offsets are relative to RBP-192, above the variable args.
	lea  rbp, [rsp + 192]
	.seh_setframe rbp, 192
	movdqu xmmword ptr [rsp + 0], xmm6
	.seh_savexmm xmm6, 0
	movdqu xmmword ptr [rsp + 16], xmm7
	.seh_savexmm xmm7, 16
	movdqu xmmword ptr [rsp + 32], xmm8
	.seh_savexmm xmm8, 32
	movdqu xmmword ptr [rsp + 48], xmm9
	.seh_savexmm xmm9, 48
	movdqu xmmword ptr [rsp + 64], xmm10
	.seh_savexmm xmm10, 64
	movdqu xmmword ptr [rsp + 80], xmm11
	.seh_savexmm xmm11, 80
	movdqu xmmword ptr [rsp + 96], xmm12
	.seh_savexmm xmm12, 96
	movdqu xmmword ptr [rsp + 112], xmm13
	.seh_savexmm xmm13, 112
	movdqu xmmword ptr [rsp + 128], xmm14
	.seh_savexmm xmm14, 128
	movdqu xmmword ptr [rsp + 144], xmm15
	.seh_savexmm xmm15, 144
	.seh_endprologue
	mov  rbx, rcx                    // the HostCall*, kept across the call
	// Reserve and fill the host stack arguments (16-byte aligned at the call).
	mov  r10, qword ptr [rbx + 24]   // stack ptr
	mov  r11, qword ptr [rbx + 32]   // nstack
	lea  rax, [r11*8]
	add  rax, 15
	and  rax, -16                    // bytes rounded up to 16
	and  rsp, -16
	sub  rsp, rax
	xor  rcx, rcx
2:
	cmp  rcx, r11
	jge  3f
	mov  rax, qword ptr [r10 + rcx*8]
	mov  qword ptr [rsp + rcx*8], rax
	inc  rcx
	jmp  2b
3:
	// SSE argument registers from xmm[0..7], 16 bytes each.
	mov  r10, qword ptr [rbx + 16]
	movups xmm0, xmmword ptr [r10 + 0]
	movups xmm1, xmmword ptr [r10 + 16]
	movups xmm2, xmmword ptr [r10 + 32]
	movups xmm3, xmmword ptr [r10 + 48]
	movups xmm4, xmmword ptr [r10 + 64]
	movups xmm5, xmmword ptr [r10 + 80]
	movups xmm6, xmmword ptr [r10 + 96]
	movups xmm7, xmmword ptr [r10 + 112]
	// Integer argument registers X0..X5 from gpr[0..5].
	mov  r9, qword ptr [rbx + 8]     // gpr ptr
	mov  rdi, qword ptr [r9 + 0]
	mov  rsi, qword ptr [r9 + 8]
	mov  rdx, qword ptr [r9 + 16]
	mov  rcx, qword ptr [r9 + 24]
	mov  r8,  qword ptr [r9 + 32]
	mov  r9,  qword ptr [r9 + 40]    // X5 (overwrites gpr ptr last)
	mov  eax, 8                      // AL = vector regs for a variadic callee
	call qword ptr [rbx + 0]         // fn
	movsd qword ptr [rbx + 40], xmm0 // out_xmm0
	mov  qword ptr [rbx + 48], rdx   // out_rdx
	movhpd qword ptr [rbx + 56], xmm0 // out_xmm0_hi (binary128 result)
	movups xmmword ptr [rbx + 64], xmm1 // out_xmm1 (the second of two doubles)
	lea  rsp, [rbp - 192]            // the xmm save area (24 + 168 below rbp)
	movdqu xmm6, xmmword ptr [rsp + 0]
	movdqu xmm7, xmmword ptr [rsp + 16]
	movdqu xmm8, xmmword ptr [rsp + 32]
	movdqu xmm9, xmmword ptr [rsp + 48]
	movdqu xmm10, xmmword ptr [rsp + 64]
	movdqu xmm11, xmmword ptr [rsp + 80]
	movdqu xmm12, xmmword ptr [rsp + 96]
	movdqu xmm13, xmmword ptr [rsp + 112]
	movdqu xmm14, xmmword ptr [rsp + 128]
	movdqu xmm15, xmmword ptr [rsp + 144]
	add  rsp, 168
	pop  rdi
	pop  rsi
	pop  rbx
	pop  rbp
	ret
	.seh_endproc

// void gesher_guest_entry_shim(): entered (System V) by a host_entry stub with
// the guest function pointer in r10, as if called directly by the host caller.
// Builds an EntryFrame and calls gesher_guest_entry_trampoline(fn, frame)
// with the Microsoft x64 ABI, then returns the guest result (rax, rdx, and
// xmm0 and xmm1 for a floating-point or vector return) to the System V caller.
//
//   struct EntryFrame { uint64_t gpr[8];          // +0:   X0..X7
//                       uint64_t xmm[8][2];       // +64:  V0..V7, 16 bytes each
//                       const uint64_t* stack;    // +192: the caller's stack args 9..
//                       uint64_t out_rdx;         // +200
//                       uint64_t out_xmm0[2];     // +208: V0
//                       uint64_t out_xmm1[2]; };  // +224: V1
//
// System V passes integer arguments 7 and 8 on the stack ([rbp+16], [rbp+24]
// after the push below); AAPCS64 passes them in X6, X7. Further stack
// arguments start at [rbp+32] and are copied to the guest stack.
	.globl gesher_guest_entry_shim
	.p2align 4
	.seh_proc gesher_guest_entry_shim
gesher_guest_entry_shim:
	push rbp
	.seh_pushreg rbp
	sub  rsp, 240
	.seh_stackalloc 240
	lea  rbp, [rsp + 240]
	.seh_setframe rbp, 240
	.seh_endprologue
	mov  qword ptr [rsp + 0], rdi
	mov  qword ptr [rsp + 8], rsi
	mov  qword ptr [rsp + 16], rdx
	mov  qword ptr [rsp + 24], rcx
	mov  qword ptr [rsp + 32], r8
	mov  qword ptr [rsp + 40], r9
	mov  rax, qword ptr [rbp + 16]
	mov  qword ptr [rsp + 48], rax
	mov  rax, qword ptr [rbp + 24]
	mov  qword ptr [rsp + 56], rax
	movups xmmword ptr [rsp + 64], xmm0
	movups xmmword ptr [rsp + 80], xmm1
	movups xmmword ptr [rsp + 96], xmm2
	movups xmmword ptr [rsp + 112], xmm3
	movups xmmword ptr [rsp + 128], xmm4
	movups xmmword ptr [rsp + 144], xmm5
	movups xmmword ptr [rsp + 160], xmm6
	movups xmmword ptr [rsp + 176], xmm7
	lea  rax, [rbp + 32]
	mov  qword ptr [rsp + 192], rax
	mov  qword ptr [rsp + 200], 0
	mov  qword ptr [rsp + 208], 0
	mov  qword ptr [rsp + 216], 0
	mov  qword ptr [rsp + 224], 0
	mov  qword ptr [rsp + 232], 0
	// Microsoft x64 call: rcx = fn, rdx = frame, 32-byte shadow space.
	mov  rcx, r10
	lea  rdx, [rsp + 0]
	sub  rsp, 32
	call gesher_guest_entry_trampoline
	add  rsp, 32
	mov  rdx, qword ptr [rsp + 200]
	movups xmm0, xmmword ptr [rsp + 208]
	movups xmm1, xmmword ptr [rsp + 224]
	add  rsp, 240
	pop  rbp
	ret
	.seh_endproc
