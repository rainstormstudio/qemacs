# Focused automated regression tests

TOP := ..
-include $(TOP)/config.mak

CC ?= cc
CFLAGS ?= -O2
CPPFLAGS += -DHAVE_QE_CONFIG_H -I$(TOP)
QE ?= $(TOP)/qe$(EXE)
PICTURE_TEST := $(TOP)/.objs/tests/test_picture$(EXE)

.PHONY: test clean

test: $(PICTURE_TEST)
	$(PICTURE_TEST)
ifdef CONFIG_SDL
	QE="$(QE)" ./test-regressions.sh
ifdef CONFIG_LINUX
	CC="$(CC)" SDL_CFLAGS="$(SDL_CFLAGS)" SDL_LIBS="$(SDL_LIBS)" ./sdl-events.sh "$(QE)"
endif
endif

$(PICTURE_TEST): test_picture.c $(TOP)/display.c $(TOP)/display.h $(TOP)/qe.h $(TOP)/config.h
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -g -Wall -o $@ test_picture.c $(TOP)/display.c

clean:
	rm -f $(PICTURE_TEST)
