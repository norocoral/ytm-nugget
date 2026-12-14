BR_CROSS      ?= $(HOME)/.cache/y1_wpe_buildroot/buildroot-2024.02.9/output/host/bin/arm-buildroot-linux-gnueabihf-
CC            := $(BR_CROSS)gcc
STRIP         := $(BR_CROSS)strip

NUGGET_DIR    := ../!nugget/main
LIBY1_DIR     := $(NUGGET_DIR)/liby1
FFMPEG_DIR    := $(NUGGET_DIR)/meui/third_party/ffmpeg_arm_static
STAGE_DIR     ?= $(NUGGET_DIR)/dist/rockbox_sdcard

CFLAGS := -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 \
          -I$(LIBY1_DIR)/include -I$(FFMPEG_DIR)/include -Ithird_party -Isrc

LDFLAGS := $(LIBY1_DIR)/build/liby1.a \
           $(LIBY1_DIR)/third_party/fdk-aac/lib/libfdk-aac.a \
           $(FFMPEG_DIR)/lib/libavformat.a \
           $(FFMPEG_DIR)/lib/libavcodec.a \
           $(FFMPEG_DIR)/lib/libswresample.a \
           $(FFMPEG_DIR)/lib/libavutil.a \
           -Wl,-Bstatic -lssl -lcrypto -Wl,-Bdynamic \
           -lpthread -lm -ldl

TARGET := build/ytm
SRCS   := src/main.c src/ytm_gfx.c src/ytm_json.c src/ytm_http.c src/ytm_api.c src/ytm_audio.c
OBJS   := $(patsubst src/%.c,build/%.o,$(SRCS))

.PHONY: all clean stage

all: $(TARGET)

build:
	mkdir -p build

build/%.o: src/%.c src/ytm_gfx.h src/ytm_json.h src/ytm_http.h src/ytm_api.h src/ytm_audio.h | build
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS) $(LIBY1_DIR)/build/liby1.a
	$(CC) $(OBJS) -o $@ $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

stage: $(TARGET)
	mkdir -p $(STAGE_DIR)/.ytm/fonts
	mkdir -p $(STAGE_DIR)/.ytm/icons
	mkdir -p $(STAGE_DIR)/.ytm/certs
	mkdir -p $(STAGE_DIR)/.ytm/offline
	mkdir -p $(STAGE_DIR)/.ytm/cache
	cp $(TARGET) $(STAGE_DIR)/.ytm/ytm
	chmod +x $(STAGE_DIR)/.ytm/ytm
	cp assets/fonts/*.ttf $(STAGE_DIR)/.ytm/fonts/
	rm -f $(STAGE_DIR)/.ytm/icons/*.svg
	cp assets/icons/*.svg $(STAGE_DIR)/.ytm/icons/
	if [ -f assets/certs/ca-certificates.crt ]; then cp assets/certs/ca-certificates.crt $(STAGE_DIR)/.ytm/certs/; fi
	cp assets/APP_MANIFEST.NUG $(STAGE_DIR)/.ytm/APP_MANIFEST.NUG
	cp assets/APP_ICN.PNG $(STAGE_DIR)/.ytm/APP_ICN.PNG

clean:
	rm -rf build
