/*
 * BubiCam - Webcam Driver Tester for Haiku OS
 * Copyright (c) 2024 BubiCam Contributors
 * MIT License
 */
#ifndef BUBICAM_VERSION_H
#define BUBICAM_VERSION_H

// APP_VERSION_STRING comes from PACKAGE_VERSION in the top-level Makefile,
// which is also what resources/BubiCam.rdef and the hpkg are built from. The
// fallback only kicks in for builds that bypass that Makefile (tests/Makefile).
#ifndef APP_VERSION_STRING
#	define APP_VERSION_STRING "0.0.0-dev"
#endif

#endif	// BUBICAM_VERSION_H
