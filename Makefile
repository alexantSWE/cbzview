CC ?= gcc
NATIVE ?= 0

OPTFLAGS ?= -O3 -flto=auto -fno-plt
ifeq ($(NATIVE),1)
OPTFLAGS += -march=native -mtune=native
endif

CFLAGS ?= $(OPTFLAGS) -Wall -Wextra
override CPPFLAGS += -D_GNU_SOURCE -DGL_GLEXT_PROTOTYPES \
                     $(shell pkg-config --cflags glfw3 libzip libturbojpeg libwebp libpng gl libavif libjxl zlib)
LIBS := $(shell pkg-config --libs glfw3 libzip libturbojpeg libwebp libpng gl libavif libjxl zlib) -lm -pthread

PREFIX ?= /usr
BINDIR = $(PREFIX)/bin
DATADIR = $(PREFIX)/share

SRC = src/archive.c \
      src/comicinfo.c \
      src/decoder.c \
      src/renderer.c \
      src/osd.c \
      src/bookmark.c \
      src/config.c \
      src/main.c

OBJ = $(SRC:.c=.o)
DEP = $(OBJ:.o=.d)
TARGET = cbzview

# Strict test configuration (ASan + UBSan + LSan + -Werror)
TEST_TARGET = tests/cbzview_tests
TEST_CFLAGS = -O1 -g -fno-omit-frame-pointer \
              -Wall -Wextra -Werror -Wshadow -Wformat=2 -Wundef \
              -fsanitize=address,undefined
TEST_CPPFLAGS = -D_GNU_SOURCE -Isrc -Itests \
                $(shell pkg-config --cflags glfw3 libzip libturbojpeg libwebp libpng gl libavif libjxl zlib)
TEST_LIBS = $(shell pkg-config --libs libzip libturbojpeg libwebp libpng libavif libjxl gl zlib) -lm -pthread
TEST_SRC = src/config.c \
           src/bookmark.c \
           src/comicinfo.c \
           src/archive.c \
           src/decoder.c \
           src/renderer.c \
           tests/test_config.c \
           tests/test_bookmark.c \
           tests/test_comicinfo.c \
           tests/test_archive.c \
           tests/test_decoder.c \
           tests/test_renderer_layout.c \
           tests/test_main.c

all: $(TARGET)

$(TARGET): $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) $(OBJ) -o $@ $(LIBS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(DEP)

test: $(TEST_SRC) tests/test_harness.h
	$(CC) $(TEST_CPPFLAGS) $(TEST_CFLAGS) $(TEST_SRC) -o $(TEST_TARGET) $(TEST_LIBS)
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ./$(TEST_TARGET)

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)
	install -Dm644 cbzview.desktop $(DESTDIR)$(DATADIR)/applications/cbzview.desktop
	install -Dm644 cbzview.svg $(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/cbzview.svg

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)
	rm -f $(DESTDIR)$(DATADIR)/applications/cbzview.desktop
	rm -f $(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/cbzview.svg

clean:
	rm -f src/*.o src/*.d $(TARGET) $(TEST_TARGET)

.PHONY: all clean install uninstall test
