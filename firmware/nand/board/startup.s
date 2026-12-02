.syntax unified
.cpu cortex-m4
.thumb

.section .isr_vector,"a",%progbits
.word _stack_top
.word Reset_Handler
.rept 13
.word Default_Handler
.endr
.word SysTick_Handler

.section .text.Reset_Handler,"ax",%progbits
.global Reset_Handler
.type Reset_Handler, %function
.thumb_func
Reset_Handler:
    ldr r0, =_data_load
    ldr r1, =_data_start
    ldr r2, =_data_end
1:  cmp r1, r2
    bcs 2f
    ldr r3, [r0], #4
    str r3, [r1], #4
    b 1b
2:  ldr r1, =_bss_start
    ldr r2, =_bss_end
    movs r3, #0
3:  cmp r1, r2
    bcs 4f
    str r3, [r1], #4
    b 3b
4:  bl SystemInit
    bl main
    b .
.size Reset_Handler, .-Reset_Handler

.type Default_Handler, %function
.thumb_func
Default_Handler:
    b .

/* TCP 빌드는 Ethernet 시간 기준용 SysTick 핸들러를 연결한다. */
.weak SysTick_Handler
.thumb_set SysTick_Handler, Default_Handler

.type Default_SystemInit, %function
.thumb_func
Default_SystemInit:
    bx lr

.weak SystemInit
.thumb_set SystemInit, Default_SystemInit

.section .note.GNU-stack,"",%progbits
