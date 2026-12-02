# VfdPEQ engine — clang++, no external deps
CXX      := clang++
SDK      := $(shell xcrun --show-sdk-path)
BUILD    := build

CXXFLAGS := -std=c++20 -arch arm64 -O2 -Wall -Wextra \
	-isysroot $(SDK) -mmacosx-version-min=12.0
# ⚠️ 见 gui/Makefile：链接行必须也带 deployment target，否则产物 minos 会变成 SDK 版本
LDFLAGS  := -mmacosx-version-min=12.0 -framework CoreAudio -framework AudioToolbox -framework CoreFoundation

SRCS := main.cpp
OBJS := $(SRCS:%.cpp=$(BUILD)/%.o)
BIN  := $(BUILD)/peq_engine

.PHONY: all clean

all: $(BIN)

$(BUILD)/%.o: %.cpp biquad.hpp config.hpp ringbuffer.hpp $(wildcard ../common/*.h) $(wildcard ../common/*.hpp)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BIN): $(OBJS)
	$(CXX) $^ $(LDFLAGS) -o $@

clean:
	rm -rf $(BUILD)
