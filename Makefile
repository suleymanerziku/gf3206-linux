# Goodix GF3206 libfprint TOD driver.
#
# Build dependencies (Ubuntu/Debian):
#   sudo apt install build-essential pkg-config libfprint-2-tod-dev libglib2.0-dev \
#        libopencv-core-dev libopencv-imgproc-dev libopencv-features2d-dev libopencv-calib3d-dev
#
#   make            driver (build/libfprint-tod-goodix-gf3206.so) and tools
#   make driver     driver only

BUILD    ?= build
CFLAGS   ?= -O2 -g -Wall
CXXFLAGS ?= -O2 -g -Wall
PKG_CONFIG ?= pkg-config

FP_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags libfprint-2-tod-1 libfprint-2 glib-2.0 gio-2.0)
FP_LIBS   ?= $(shell $(PKG_CONFIG) --libs libfprint-2-tod-1 libfprint-2 glib-2.0 gobject-2.0 gio-2.0)
GLIB_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags glib-2.0)
GLIB_LIBS   ?= $(shell $(PKG_CONFIG) --libs glib-2.0)
# OpenCV: only these modules are needed, so link them directly instead of opencv4.pc
CV_CFLAGS ?= -I/usr/include/opencv4
CV_LIBS   ?= -lopencv_calib3d -lopencv_features2d -lopencv_imgproc -lopencv_flann -lopencv_core

DRIVER := $(BUILD)/libfprint-tod-goodix-gf3206.so
TOOLS  := $(BUILD)/gf3206 $(BUILD)/fptest $(BUILD)/gfeval $(BUILD)/gfwho

all: driver tools
driver: $(DRIVER)
tools: $(TOOLS)

$(BUILD):
	mkdir -p $@

$(BUILD)/gf3206-match.o: src/gf3206-match.cpp src/gf3206-match.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -std=c++17 -fPIC -c -o $@ $< $(CV_CFLAGS)

$(BUILD)/gf3206-tod.o: src/gf3206-tod.c src/gf3206-hw.inc src/gf3206-match.h | $(BUILD)
	$(CC) $(CFLAGS) -Wno-parentheses -fPIC -c -o $@ $< $(FP_CFLAGS)

$(DRIVER): $(BUILD)/gf3206-tod.o $(BUILD)/gf3206-match.o
	$(CXX) -shared -Wl,-z,defs -Wl,--as-needed -o $@ $^ $(FP_LIBS) $(CV_LIBS) -lm

# standalone probe / capture / dataset collection tool (no libfprint)
$(BUILD)/gf3206: tools/gf3206.c | $(BUILD)
	$(CC) $(CFLAGS) -Wno-parentheses -o $@ $<

# libfprint public-API harness: list / capture / enroll / verify
$(BUILD)/fptest: tools/fptest.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(FP_CFLAGS) $(FP_LIBS)

# matcher evaluation on a collected dataset
$(BUILD)/gfeval: tools/gfeval.c $(BUILD)/gf3206-match.o
	$(CXX) $(CFLAGS) -Isrc -x c $< -x none $(BUILD)/gf3206-match.o -o $@ $(GLIB_CFLAGS) $(GLIB_LIBS) $(CV_LIBS)

$(BUILD)/gfwho: tools/gfwho.c $(BUILD)/gf3206-match.o
	$(CXX) $(CFLAGS) -Isrc -x c $< -x none $(BUILD)/gf3206-match.o -o $@ $(GLIB_CFLAGS) $(GLIB_LIBS) $(CV_LIBS)

clean:
	rm -rf $(BUILD)

.PHONY: all driver tools clean
