.text
.globl syscall
.type syscall, @function
syscall:
    mov %rdi, %rax
    mov %rsi, %rdi
    mov %rdx, %rsi
    mov %rcx, %rdx
    mov %r8, %r10
    mov %r9, %r8
    mov 8(%rsp), %r9
    syscall
    mov %rax, %rdi
    jmp __syscall_result
.size syscall, .-syscall

.section .note.GNU-stack,"",@progbits
.text
.globl __signal_restorer
.type __signal_restorer, @function
__signal_restorer:
    mov $15, %rax
    syscall
    ud2
.size __signal_restorer, .-__signal_restorer
