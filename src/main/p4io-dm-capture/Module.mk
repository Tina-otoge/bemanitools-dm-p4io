exes                    += p4io-dm-capture

ldflags_p4io-dm-capture := \
    -lsetupapi \
    -lwinmm \

libs_p4io-dm-capture    := \
    p4iodrv \
    util \

src_p4io-dm-capture     := \
    acio-stream.c \
    bus.c \
    com.c \
    jamma.c \
    outlog.c \
    sci.c \
    main.c \
