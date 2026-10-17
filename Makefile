# BubiCam - Webcam Driver Tester for Haiku OS
# MIT License

NAME = BubiCam
TYPE = APP
APP_MIME_SIG = application/x-vnd.BubiCam

SRCS = \
	src/BubiCamApp.cpp \
	src/MainWindow.cpp \
	src/views/VideoPreviewView.cpp \
	src/views/DriverInfoView.cpp \
	src/views/DriverTestView.cpp \
	src/views/USBPacketView.cpp \
	src/views/ProbeTraceView.cpp \
	src/views/SyslogView.cpp \
	src/views/VUMeterView.cpp \
	src/views/WebcamControlsView.cpp \
	src/views/LEDView.cpp \
	src/views/DeskbarReplicant.cpp \
	src/views/PreviewReplicant.cpp \
	src/mcp/MCPServer.cpp \
	src/utils/ExportUtils.cpp \
	src/utils/IconUtils.cpp \
	src/utils/NotificationUtils.cpp \
	src/utils/VideoFilter.cpp \
	src/services/StreamServer.cpp \
	src/services/VideoRecorder.cpp

RDEFS = resources/BubiCam.rdef

LIBS = be media tracker translation localestub device shared network jpeg webcam $(STDCPPLIBS)

LIBPATHS = lib/libwebcam/objects.x86_64-cc13-release

SYSTEM_INCLUDE_PATHS = /boot/system/develop/headers/private/shared

LOCAL_INCLUDE_PATHS = src src/views src/webcam src/mcp src/utils src/services lib/libwebcam/include

OPTIMIZE := FULL

LOCALES = en it de zh ja

# Single source of truth for the version. PACKAGE_VERSION feeds the hpkg built
# by "make package", the app_version resource in resources/BubiCam.rdef (the
# rdef is run through the C preprocessor, so these macros reach it) and the
# version BubiCam reports over MCP and in its About window.
PACKAGE_VERSION  = 2.1.1
PACKAGE_REVISION = 1
PACKAGE_ARCH     = x86_64

APP_VERSION_MAJOR  = $(word 1,$(subst ., ,$(PACKAGE_VERSION)))
APP_VERSION_MIDDLE = $(word 2,$(subst ., ,$(PACKAGE_VERSION)))
APP_VERSION_MINOR  = $(word 3,$(subst ., ,$(PACKAGE_VERSION)))

DEFINES = \
	APP_VERSION_MAJOR=$(APP_VERSION_MAJOR) \
	APP_VERSION_MIDDLE=$(APP_VERSION_MIDDLE) \
	APP_VERSION_MINOR=$(APP_VERSION_MINOR) \
	APP_VERSION_STRING='"$(PACKAGE_VERSION)"'

WARNINGS = ALL

SYMBOLS :=

DEBUGGER :=

COMPILER_FLAGS =

# Runtime library search for libwebcam.so:
#  1. the real build dir (relative to the binary) - used during development so
#     the app always loads the freshly built libwebcam.so and can never run a
#     stale copy sitting next to it (that skew caused a double-free crash);
#  2. $ORIGIN - used for distribution, where libwebcam.so ships next to BubiCam.
LINKER_FLAGS = -Wl,-rpath,'$$ORIGIN/../lib/libwebcam/objects.x86_64-cc13-release' -Wl,-rpath,'$$ORIGIN'

DRIVER_PATH =

# "make install" drops the app and its library into the writable non-packaged
# hierarchy (~/config/apps is read-only packagefs). Install the hpkg built by
# "make package" for a system-wide install instead.
INSTALL_DIR = $(shell finddir B_USER_NONPACKAGED_DIRECTORY)/apps/BubiCam

include $(BUILDHOME)/etc/makefile-engine

# --- libwebcam.so ------------------------------------------------------------
# libwebcam.so is a separate makefile-engine project. Recurse into it so a
# plain "make" can never link the app against a stale library; the sub-make is
# a no-op when nothing there changed.
LIBWEBCAM := lib/libwebcam/objects.x86_64-cc13-release/libwebcam.so

.PHONY: libwebcam package

libwebcam:
	@$(MAKE) --no-print-directory -C lib/libwebcam

$(LIBWEBCAM): libwebcam

$(TARGET): $(LIBWEBCAM)

# A version bump changes only this Makefile, but APP_VERSION_* is baked into
# the compiled resources (app_version) and into the objects that use
# src/Version.h - so a Makefile edit has to invalidate both.
$(OBJS) $(RSRCS): Makefile

# The engine's install rule copies only the executable; libwebcam.so has to
# land next to it for the $ORIGIN rpath to find it, and the locale catalogs
# have to be installed separately (a relink would drop bound-in resources).
install :: default
	copyattr --data $(LIBWEBCAM) "$(INSTALL_DIR)"/libwebcam.so
	@mkdir -p "$(CATALOGS_DIR)"
	@$(MAKE) --no-print-directory catalogsinstall

# --- hpkg --------------------------------------------------------------------
# "make package" builds the binaries, binds the locale catalogs into the
# executable's resources and produces the release hpkg from
# packaging/bubicam.PackageInfo. The version comes from PACKAGE_VERSION /
# PACKAGE_REVISION, defined above with the rest of the version macros.
PACKAGE_FILE     = bubicam-$(PACKAGE_VERSION)-$(PACKAGE_REVISION)-$(PACKAGE_ARCH).hpkg
PACKAGE_STAGE    = $(OBJ_DIR)/package

package: default
	@$(MAKE) --no-print-directory bindcatalogs
	rm -rf "$(PACKAGE_STAGE)"
	mkdir -p "$(PACKAGE_STAGE)/apps/BubiCam"
	mkdir -p "$(PACKAGE_STAGE)/data/deskbar/menu/Applications"
	mkdir -p "$(PACKAGE_STAGE)/documentation/packages/bubicam"
	copyattr --data $(TARGET) "$(PACKAGE_STAGE)/apps/BubiCam/BubiCam"
	copyattr --data $(LIBWEBCAM) "$(PACKAGE_STAGE)/apps/BubiCam/libwebcam.so"
	ln -sfn ../../../../apps/BubiCam/BubiCam \
		"$(PACKAGE_STAGE)/data/deskbar/menu/Applications/BubiCam"
	cp dist/README.txt dist/README_EN.txt \
		"$(PACKAGE_STAGE)/documentation/packages/bubicam/"
	sed -e 's/@VERSION@/$(PACKAGE_VERSION)/g' \
		-e 's/@REVISION@/$(PACKAGE_REVISION)/g' \
		packaging/bubicam.PackageInfo > "$(PACKAGE_STAGE)/.PackageInfo"
	rm -f "$(PACKAGE_FILE)"
	package create -C "$(PACKAGE_STAGE)" "$(CURDIR)/$(PACKAGE_FILE)"
	@echo "--> $(PACKAGE_FILE)"
