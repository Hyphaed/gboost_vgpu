# gb-pvg-probe - Lilu plugin build. Flags below are not guessed: they were
# extracted verbatim from a real `xcodebuild -project Lilu.xcodeproj build`
# run against this project's own Lilu checkout (captured via its logged
# CompileC/Ld invocations), not reconstructed from Xcode setting names. See
# README.md for the open items this build depends on.

SDKROOT     := $(shell xcrun --sdk macosx --show-sdk-path)
# Override on the command line if this tree isn't sitting inside the full
# greenboost_vgpu repo layout (e.g. `make LILU_DIR=../Lilu` for an ad-hoc
# guest-side build directory).
LILU_DIR    ?= ../../../../greenboost_vgpu_source/Lilu
MACKERNELSDK_DIR := $(LILU_DIR)/MacKernelSDK
KERNEL_PRIVATE_HEADERS := $(SDKROOT)/System/Library/Frameworks/Kernel.framework/PrivateHeaders

PRODUCT_NAME := GbPvgProbe
MODULE_VERSION := 1.0.0
KEXT_BUNDLE := $(PRODUCT_NAME).kext

CXX := $(shell xcrun --sdk macosx --find clang++)

CXXFLAGS := -x c++ -target x86_64-apple-macos10.6 -isysroot $(SDKROOT) \
	-nostdinc -std=c++1y -fno-cxx-modules -fno-builtin -fno-exceptions -fno-rtti \
	-fno-sanitize=vptr -O3 -fno-common \
	-DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -DDEBUG \
	-DPRODUCT_NAME=$(PRODUCT_NAME) -DMODULE_VERSION=\"$(MODULE_VERSION)\" \
	-fapple-kext -fasm-blocks -funroll-loops -g -fvisibility=hidden \
	-I$(KERNEL_PRIVATE_HEADERS) \
	-I$(MACKERNELSDK_DIR)/Headers \
	-I$(LILU_DIR)/Lilu \
	-mmmx -msse -msse2 -msse3 -mfpmath=sse -mssse3 -ftree-vectorize \
	-fno-non-call-exceptions -fno-asynchronous-unwind-tables -nostdlib

LDFLAGS := -target x86_64-apple-macos10.6 -isysroot $(SDKROOT) -O3 \
	-nostdlib -static -Xlinker -kext -lkmodc++ -lkmod -lcc_kext

SOURCES := GbPvgProbe.cpp Plugin.cpp
OBJECTS := $(SOURCES:.cpp=.o)

.PHONY: all clean

all: $(KEXT_BUNDLE)

%.o: %.cpp GbPvgProbe.hpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KEXT_BUNDLE): $(OBJECTS) Info.plist
	rm -rf $(KEXT_BUNDLE)
	mkdir -p $(KEXT_BUNDLE)/Contents/MacOS
	cp Info.plist $(KEXT_BUNDLE)/Contents/Info.plist
	$(CXX) $(LDFLAGS) $(OBJECTS) -o $(KEXT_BUNDLE)/Contents/MacOS/$(PRODUCT_NAME)
	@# No codesign step: the real Lilu.kext build (via its own official
	@# Xcode project) also ships unsigned - this VM's OpenCore/AMFI setup
	@# already tolerates unsigned third-party kexts (Lilu, WhateverGreen).
	@echo "Built $(KEXT_BUNDLE)"

clean:
	rm -rf $(OBJECTS) $(KEXT_BUNDLE)
