.text
.globl start_thread
.type start_thread, @function
start_thread:
    mov $435, %rax
    syscall
    test %rax, %rax
    jnz 1f
    call network_thread
    mov $60, %rax
    xor %rdi, %rdi
    syscall
    ud2
1:  ret
.size start_thread, .-start_thread
.section .note.GNU-stack,"",@progbits
