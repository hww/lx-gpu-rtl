        MOV     R0, DATA0       ; word 0: load_words (количество 16-битных слов, чётное)
        MOV     R1, DATA0       ; word 1: load_addr (куда загрузить в ROM)
        MOV     R4, DATA0       ; word 2: entry_addr (откуда запустить, или 0xFFFF = только загрузка)
        MOV     ROMA, R1
        OR      R0, R0          ; обновляем флаг Z (если длина пакета == 0)
        JMP.EQ  run_entry       ; при нулевой длине сразу переходим к запуску R4
copy_loop:
        MOV     R2, DATA0
        MOV     ROML, R2
        MOV     R3, DATA0
        MOV     ROMH, R3
        SUB     R0, #2
        JMP.NE  copy_loop
run_entry:
        CMP     R4, #-1         ; если entry_addr == 0xFFFF — это чистая загрузка данных/прошивки
        JMP.EQ  load_only_halt
        JMP     R4              ; иначе запускаем нужный шейдер по адресу R4
load_only_halt:
        IRQ     0
        HALT    0
