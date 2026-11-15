        .text
        .global _start
_start:
        and $-16, %rsp
        call main
        mov %eax, %edi
        mov $231, %eax
        syscall
        ud2

        .section .note.GNU-stack,"",@progbits
