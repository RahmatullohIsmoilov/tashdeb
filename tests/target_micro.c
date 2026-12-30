/*
 * target_micro: the smallest useful program to watch in Tashdeb.
 *
 * No C runtime, no imports. The first instruction at _start sets up a
 * 64-iteration loop, and the program then exits with code 0:
 *
 *   - r8  holds a single 1 bit that SHL walks from bit 0 to bit 63 and out into CF
 *   - rax, rdx mix with ADD, XOR and ROR, so their high bits churn
 *   - push / xor [rsp] / pop writes, updates and reads the stack
 *   - "jnz 2f" is taken or not depending on data; "jnz 1b" is the backward loop
 *
 * Only registers that both the Linux and Windows ABIs let us overwrite are used.
 */

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER)

__asm__(
    ".intel_syntax noprefix\n"
    ".text\n"
    ".globl _start\n"
    "_start:\n"
    "    mov   ecx, 64\n"
    "    mov   r8d, 1\n"
    "    xor   eax, eax\n"
    "    xor   edx, edx\n"
    "    xor   r9d, r9d\n"
    "1:\n"
    "    add   rax, r8\n"
    "    xor   rdx, rax\n"
    "    shl   r8, 1\n"
    "    ror   rdx, 7\n"
    "    push  rdx\n"
    "    xor   qword ptr [rsp], rcx\n"
    "    pop   r10\n"
    "    test  r10b, 1\n"
    "    jnz   2f\n"
    "    add   r9, r10\n"
    "2:\n"
    "    dec   ecx\n"
    "    jnz   1b\n"
#if defined(_WIN32)
    "    xor   eax, eax\n"
    "    ret\n"
#else
    "    mov   eax, 60\n" /* SYS_exit */
    "    xor   edi, edi\n"
    "    syscall\n"
#endif
    ".att_syntax prefix\n");

#elif defined(_MSC_VER) && defined(_M_X64)

/*
 * MSVC has no inline assembly on x64, and compiled C would put a stack-frame
 * prologue before the loop. These are the same instructions, pre-assembled.
 * test_target_micro disassembles the finished program and checks every one.
 */
#pragma section(".text")
__declspec(allocate(".text")) const unsigned char _start[] = {
    0xB9, 0x40, 0x00, 0x00, 0x00,       /*    mov  ecx, 64      */
    0x41, 0xB8, 0x01, 0x00, 0x00, 0x00, /*    mov  r8d, 1       */
    0x31, 0xC0,                         /*    xor  eax, eax     */
    0x31, 0xD2,                         /*    xor  edx, edx     */
    0x45, 0x31, 0xC9,                   /*    xor  r9d, r9d     */
    0x4C, 0x01, 0xC0,                   /* 1: add  rax, r8      */
    0x48, 0x31, 0xC2,                   /*    xor  rdx, rax     */
    0x49, 0xD1, 0xE0,                   /*    shl  r8, 1        */
    0x48, 0xC1, 0xCA, 0x07,             /*    ror  rdx, 7       */
    0x52,                               /*    push rdx          */
    0x48, 0x31, 0x0C, 0x24,             /*    xor  [rsp], rcx   */
    0x41, 0x5A,                         /*    pop  r10          */
    0x41, 0xF6, 0xC2, 0x01,             /*    test r10b, 1      */
    0x75, 0x03,                         /*    jnz  2f           */
    0x4D, 0x01, 0xD1,                   /*    add  r9, r10      */
    0xFF, 0xC9,                         /* 2: dec  ecx          */
    0x75, 0xDF,                         /*    jnz  1b           */
    0x31, 0xC0,                         /*    xor  eax, eax     */
    0xC3,                               /*    ret               */
};

#else
#error "target_micro supports x86_64 only"
#endif
