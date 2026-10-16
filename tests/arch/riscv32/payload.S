#if CONFIG_SELFTEST
.section .rodata, "a"
.balign 16

.global user_text_start, user_text_end
user_text_start:
.incbin USER_TEXT_FILE
user_text_end:

#endif
