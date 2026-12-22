SDK := $(shell xcrun --show-sdk-path)
MACOS_MIN ?= 15.5
KEXT := build/OpenUSB4.kext
BIN  := $(KEXT)/Contents/MacOS/OpenUSB4

COMMON_FLAGS := \
	-arch x86_64 \
	-mmacosx-version-min=$(MACOS_MIN) \
	-isysroot $(SDK) \
	-mkernel \
	-DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
	-fno-builtin -fno-common -fno-stack-protector \
	-Wall -Wextra -Wno-deprecated-declarations -Wno-inconsistent-missing-override -O2 \
	-I$(SDK)/System/Library/Frameworks/Kernel.framework/Headers \
	-I$(SDK)/System/Library/Frameworks/Kernel.framework/PrivateHeaders

CXXFLAGS := $(COMMON_FLAGS) -std=gnu++17 -fno-exceptions -fno-rtti -fno-use-cxa-atexit -fapple-kext
CFLAGS   := $(COMMON_FLAGS) -std=gnu11

LDFLAGS := \
	-arch x86_64 \
	-mmacosx-version-min=$(MACOS_MIN) \
	-isysroot $(SDK) \
	-Xlinker -kext \
	-nostdlib \
	-lkmodc++ -lkmod

.PHONY: all clean check

all: $(BIN)

build:
	mkdir -p build

build/OpenUSB4.o: OpenUSB4.cpp OpenUSB4.hpp USB4Regs.hpp TBReportNodes.hpp | build
	clang++ $(CXXFLAGS) -c OpenUSB4.cpp -o $@

build/TBReportNodes.o: TBReportNodes.cpp TBReportNodes.hpp USB4Regs.hpp | build
	clang++ $(CXXFLAGS) -c TBReportNodes.cpp -o $@

build/OpenUSB4_info.o: OpenUSB4_info.c | build
	clang $(CFLAGS) -c OpenUSB4_info.c -o $@

$(BIN): build/OpenUSB4.o build/TBReportNodes.o build/OpenUSB4_info.o Info.plist
	mkdir -p $(KEXT)/Contents/MacOS
	cp Info.plist $(KEXT)/Contents/Info.plist
	clang++ $(LDFLAGS) build/OpenUSB4.o build/TBReportNodes.o build/OpenUSB4_info.o -o $(BIN)
	@echo "Built $(KEXT) successfully."

check: $(BIN)
	plutil -lint $(KEXT)/Contents/Info.plist
	file $(BIN)
	nm -u $(BIN)

clean:
	rm -rf build
