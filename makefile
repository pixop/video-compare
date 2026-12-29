DEBUG_FLAGS ?= -g3
CXXFLAGS = $(DEBUG_FLAGS) $(OPTFLAGS) -std=c++14 -D__STDC_CONSTANT_MACROS \
		   -Wall -Wextra -Wno-deprecated -Wno-deprecated-declarations \
		   -Wdisabled-optimization -Wctor-dtor-privacy \
		   -Woverloaded-virtual -Wno-unused -Wno-missing-field-initializers
CXXFLAGS += -Isrc -Ithird_party

EXE =

ifneq ($(filter MINGW%,$(shell uname)),)
  EXE = .exe
  ifeq ($(MSYSTEM),UCRT64)
    CXX = g++
    LDLIBS = -pthread
  else
    CXX = x86_64-w64-mingw32-g++
    USE_PINNED_WINDOWS_DEPS ?= 1
  endif

  # UCRT64 normally uses MSYS2 packages. Release builds opt into the
  # downloaded Gyan/SDL headers and import libraries with the same compiler.
  ifeq ($(USE_PINNED_WINDOWS_DEPS),1)
    include windows_deps.mk
    FFMPEG_VERSION = $(GYAN_FFMPEG_VERSION)-$(GYAN_FFMPEG_VARIANT)

    FFMPEG_PATH = ffmpeg-$(FFMPEG_VERSION)
    SDL3_PATH = SDL3-devel-$(SDL3_VERSION)-mingw/SDL3-$(SDL3_VERSION)/x86_64-w64-mingw32
    SDL3_TTF_PATH = SDL3_ttf-devel-$(SDL3_TTF_VERSION)-mingw/SDL3_ttf-$(SDL3_TTF_VERSION)/x86_64-w64-mingw32

    CXXFLAGS += -I$(FFMPEG_PATH)/include/ \
                -I$(SDL3_PATH)/include/ \
                -I$(SDL3_TTF_PATH)/include/
    LDLIBS += -L$(FFMPEG_PATH)/lib/ \
              -L$(SDL3_PATH)/lib/ \
              -L$(SDL3_TTF_PATH)/lib/
  endif
else
  CXX = g++
  LDLIBS = -pthread
endif

# Apple Clang 17 exhibited an optimization-dependent SDR difference failure
# with -Ofast; upstream LLVM Clang passed the same exhaustive test.
# Detect the selected compiler (including make CXX=...), not the host platform.
OPTFLAGS = -Ofast
ifneq ($(findstring Apple clang,$(shell $(CXX) --version 2>/dev/null)),)
  OPTFLAGS = -O3
endif

ifneq "$(wildcard /opt/homebrew)" ""
  CXXFLAGS += -I/opt/homebrew/include/
  LDLIBS += -L/opt/homebrew/lib/
  BINDIR = /opt/homebrew/bin/
else ifneq "$(wildcard /opt/local)" ""
  CXXFLAGS += -I/opt/local/include/
  LDLIBS += -L/opt/local/lib/
  BINDIR = /opt/local/bin/
else
  CXXFLAGS += -I/usr/local/include/
  LDLIBS += -L/usr/local/lib/
  BINDIR = /usr/local/bin/
endif

ifneq "$(wildcard /usr/include/ffmpeg)" ""
  CXXFLAGS += -I/usr/include/ffmpeg
endif

# Optional local SDL3 prefix (e.g. /tmp/video-compare-sdl3-prefix from a source build).
# Usage: make SDL3_PREFIX=/path/to/prefix
SDL3_PREFIX ?=
ifneq ($(SDL3_PREFIX),)
  CXXFLAGS += -I$(SDL3_PREFIX)/include
  LDLIBS += -L$(SDL3_PREFIX)/lib -Wl,-rpath,$(SDL3_PREFIX)/lib
  export PKG_CONFIG_PATH := $(SDL3_PREFIX)/lib/pkgconfig$(if $(PKG_CONFIG_PATH),:$(PKG_CONFIG_PATH),)
endif

# Default: don't use pkg-config unless user explicitly enables it
# Usage: make USE_PKG_CONFIG=1
USE_PKG_CONFIG ?= 0

ifeq ($(USE_PKG_CONFIG),1)
  modules := libavformat libavcodec libavfilter libavutil libswscale libswresample sdl3 sdl3-ttf
  module_libs := $(shell pkg-config --libs $(modules))
  ifeq ($(module_libs),)
    $(error FFmpeg, SDL3 and SDL3_ttf development packages are required; check PKG_CONFIG_PATH)
  endif
  CXXFLAGS := $(shell pkg-config --cflags $(modules)) $(CXXFLAGS)
  LDLIBS := $(module_libs) $(LDLIBS)
else
  LDLIBS += -lavformat -lavcodec -lavfilter -lavutil -lswscale -lswresample -lSDL3_ttf -lSDL3
endif

src = $(wildcard src/*.cpp)
obj = $(src:.cpp=.o)
dep = $(obj:.o=.d)
target = video-compare$(EXE)

all: $(target)

$(target): $(obj)
	$(CXX) -o $@ $^ $(LDLIBS)

-include $(dep)

%.o: %.cpp
	$(COMPILE.cpp) -MMD -MP -o $@ $<

include tests/tests.mk

.PHONY: clean
clean:
	# Also remove root-level objects/deps left by the pre-src/ layout.
	$(RM) $(obj) $(target) $(dep) $(test_artifacts) $(notdir $(obj)) $(notdir $(dep))

install: $(target)
	install -s $(target) $(BINDIR)
