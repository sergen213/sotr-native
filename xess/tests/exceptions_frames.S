// Frames and tables that clang does not write: far saves, chained unwind data, a handler of our own,
// and the parts of the compressed C++ tables that only Microsoft's compiler uses.
    .text

// int keptRegisters(void (*body)()): the number of registers that body() did not keep. All of them must hold.
    .globl keptRegisters
    .seh_proc keptRegisters
keptRegisters:
    .irp r, rbx, rbp, rsi, rdi, r12, r13, r14, r15
    push %\r
    .seh_pushreg %\r
    .endr
    sub $0xC8, %rsp
    .seh_stackalloc 0xC8
    .irp n, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    movaps %xmm\n, (\n-4)*16(%rsp)
    .seh_savexmm %xmm\n, (\n-4)*16
    .endr
    .seh_endprologue
    .irp n, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    mov $0x1000+\n, %eax
    movq %rax, %xmm\n
    .endr
    mov $0x5501, %rbx
    mov $0x5502, %rbp
    mov $0x5503, %rsi
    mov $0x5504, %rdi
    mov $0x5505, %r12
    mov $0x5506, %r13
    mov $0x5507, %r14
    mov $0x5508, %r15
    call *%rcx
    xor %eax, %eax
    .macro differs r, value
    cmp $\value, \r
    setne %cl
    movzbl %cl, %ecx
    add %ecx, %eax
    .endm
    differs %rbx, 0x5501
    differs %rbp, 0x5502
    differs %rsi, 0x5503
    differs %rdi, 0x5504
    differs %r12, 0x5505
    differs %r13, 0x5506
    differs %r14, 0x5507
    differs %r15, 0x5508
    .irp n, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    movq %xmm\n, %rdx
    differs %rdx, 0x1000+\n
    movaps (\n-4)*16(%rsp), %xmm\n
    .endr
    add $0xC8, %rsp
    .irp r, r15, r14, r13, r12, rdi, rsi, rbp, rbx
    pop %\r
    .endr
    ret
    .seh_endproc

// void clobberRegisters(void (*thrower)()): saves everything far away in a frame of a megabyte, destroys it,
// and throws from a second part of the function that saves one more. The tables are chained by hand.
    .globl clobberRegisters
clobberRegisters:
    sub $0x100208, %rsp
    .set slot, 0x90000
    .irp r, rbp, rsi, rdi, r12, r13, r14, r15
    mov %\r, slot(%rsp)
    .set slot, slot+8
    .endr
    .irp n, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    movaps %xmm\n, 0x100000+\n*16(%rsp)
    .endr
.Lsaved:
    .irp r, rbp, rsi, rdi, r12, r13, r14, r15
    mov $-1, %\r
    .endr
    .irp n, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    pcmpeqd %xmm\n, %xmm\n
    .endr
.Lpart:
    mov %rbx, 0x40(%rsp)
.LpartSaved:
    mov $-1, %rbx
    call *%rcx
    nop
    ud2
.LpartEnd:
    .section .pdata, "dr"
    .long clobberRegisters@IMGREL, .Lpart@IMGREL, .Lfirst@IMGREL
    .long .Lpart@IMGREL, .LpartEnd@IMGREL, .Lchained@IMGREL
    .section .xdata, "dr"
    .p2align 2
.Lfirst:
    .byte 1, .Lsaved-clobberRegisters, 54, 0
    .irp n, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6
    .byte .Lsaved-clobberRegisters, \n<<4|9
    .long 0x100000+\n*16
    .endr
    .set slot, 0x90030
    .irp n, 15, 14, 13, 12, 7, 6, 5
    .byte .Lsaved-clobberRegisters, \n<<4|5
    .long slot
    .set slot, slot-8
    .endr
    .byte .Lsaved-clobberRegisters, 0x11
    .long 0x100208
.Lchained:
    .byte 0x21, .LpartSaved-.Lpart, 2, 0
    .byte .LpartSaved-.Lpart, 0x34
    .short 0x40/8
    .long clobberRegisters@IMGREL, .Lpart@IMGREL, .Lfirst@IMGREL
    .text

// int customHandler(): its handler unwinds to customTarget and says what to return there.
    .globl customHandler
    .globl customTarget
    .seh_proc customHandler
customHandler:
    .seh_handler unwindingHandler, @unwind, @except
    sub $0x28, %rsp
    .seh_stackalloc 0x28
    .seh_endprologue
    call raiseForCustom
    xor %eax, %eax
customTarget:
    add $0x28, %rsp
    ret
    .seh_handlerdata
    .long 0
    .text
    .seh_endproc

// int indexed(int which): try { throwFor(which); return -1; } catch (int i) { return i % 2 ? 200 + i : 100 + i; }
// catch (...) { return 300; }, with one object around the try block and three in it.
// The frame starts at %rbp-0x20. Objects at 0x28 and 0x38, a pointer to the latter at 0x30, the caught int at 0x40.
    .globl indexed
    .seh_proc indexed
indexed:
    .seh_handler __CxxFrameHandler4, @unwind, @except
    push %rbp
    .seh_pushreg %rbp
    sub $0x60, %rsp
    .seh_stackalloc 0x60
    lea 0x20(%rsp), %rbp
    .seh_setframe %rbp, 0x20
    .seh_endprologue
    movl $71, 0x08(%rbp)
    movl $72, 0x18(%rbp)
    lea 0x18(%rbp), %rax
    mov %rax, 0x10(%rbp)
.Lcall:
    call throwFor
.Lafter:
    nop
    mov $-1, %eax
    jmp .Ldone
    .skip 200, 0xCC // So that the next offsets need two bytes.
.Leven:
    mov 0x20(%rbp), %eax
    add $100, %eax
    jmp .Ldone
.Lodd:
    mov 0x20(%rbp), %eax
    add $200, %eax
    jmp .Ldone
.Lany:
    mov $300, %eax
.Ldone:
    lea 0x40(%rbp), %rsp
    pop %rbp
    ret
    .seh_handlerdata
    .long .Linfo@IMGREL
    .text
    .seh_endproc

    .seh_proc catchInt // Answers which way to go on.
catchInt:
    .seh_handler __CxxFrameHandler4, @unwind, @except
    mov %rdx, 0x10(%rsp)
    push %rbp
    .seh_pushreg %rbp
    sub $0x20, %rsp
    .seh_stackalloc 0x20
    .seh_endprologue
    lea 0x20(%rdx), %rbp
    mov 0x20(%rbp), %eax
    cmp $4, %eax
    jne 1f
    call throwFloat
    nop
1:  and $1, %eax
    add $0x20, %rsp
    pop %rbp
    ret
    .seh_handlerdata
    .long .LcatchInfo@IMGREL
    .text
    .seh_endproc

catchAny: // There is only one way on, whatever this returns.
    mov $12345, %eax
    ret

    .seh_proc destroyThird
destroyThird:
    sub $0x28, %rsp
    .seh_stackalloc 0x28
    .seh_endprologue
    lea .Lthird(%rip), %rcx
    call noteDestroyed
    nop
    add $0x28, %rsp
    ret
    .seh_endproc

    .section .rdata, "dr"
    .globl "??_7type_info@@6B@" // Named by every type descriptor, used by none of the tests.
"??_7type_info@@6B@":
    .quad 0
.Lthird:
    .long 73
.Linfo: // Flags of the optimizer, an unwind map, a try map, only C++ exceptions.
    .byte 0x3C, 5<<1
    .long .Lunwind@IMGREL, .Ltries@IMGREL, .Lips@IMGREL
.LcatchInfo: // A catch block. Its function's frame is saved 0x38 above its own.
    .byte 0x21
    .long .LcatchIps@IMGREL
    .byte 0x38<<1
.Lunwind:
    .byte 5<<1
.L0: // Destructor of the object at 0x28, then nothing: the link leads out of the table.
    .byte (1<<2|1)<<1
    .long noteDestroyed@IMGREL
    .byte 0x28<<1
.L1: // The try block begins.
    .byte ((.L1-.L0)<<2)<<1
.L2: // Destructor of the object that 0x30 points to.
    .byte ((.L2-.L1)<<2|2)<<1
    .long noteDestroyed@IMGREL
    .byte 0x30<<1
.L3: // A function.
    .byte ((.L3-.L2)<<2|3)<<1
    .long destroyThird@IMGREL
.L4: // The catch blocks.
    .byte ((.L4-.L0)<<2)<<1
.Ltries:
    .byte 1<<1, 1<<1, 3<<1, 4<<1
    .long .Lhandlers@IMGREL
.Lhandlers:
    .byte 2<<1
    .byte 0x26 // Type, object, two offsets to go on at.
    .long "??_R0H@8"@IMGREL
    .byte 0x40<<1
    .long catchInt@IMGREL
    .short (.Leven-indexed)*4+1, (.Lodd-indexed)*4+1
    .byte 0x19, 0x40<<1 // Adjectives: "...". One address to go on at.
    .long catchAny@IMGREL
    .long .Lany@IMGREL
.Lips: // Distances and states + 1.
    .byte 3<<1, 0, 0, (.Lcall-indexed)<<1, 4<<1, (.Lafter+1-.Lcall)<<1, 0
.LcatchIps:
    .byte 1<<1, 0, 1<<1
