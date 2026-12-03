/*
 * BubiCam - Webcam Driver Tester for Haiku OS
 * Copyright (c) 2024 BubiCam Contributors
 * MIT License
 */

#ifndef WEBCAM_DEVICE_H
#define WEBCAM_DEVICE_H

#include <String.h>
#include <Bitmap.h>
#include <Locker.h>
#include <Looper.h>
#include <MediaRoster.h>
#include <MediaNode.h>
#include <MediaAddOn.h>
#include <TimeSource.h>
#include <BufferGroup.h>
#include <ObjectList.h>

#include "USBVideoParser.h"

class VideoConsumer;
class AudioConsumer;
class AudioSink;

// Default messages posted to the capture target looper.
// They are owned by the capture library (not the application) so the
// component has no backward dependency on any app header. Override them
// per-capture via StartCapture() to plug into your own message protocol.
enum {
	MSG_WEBCAM_FRAME		= 'frcv',
	MSG_WEBCAM_AUDIO_LEVEL	= 'audl'
};

// Video format information
struct VideoFormat {
	int32		width;
	int32		height;
	float		frameRate;
	char		colorSpace[32];

	VideoFormat()
		: width(0), height(0), frameRate(0.0f)
	{
		colorSpace[0] = '\0';
	}
};


// USB device information - encapsulates all USB-related device data.
// This struct groups the 9 USB-related fields that were previously
// separate member variables, improving code organization.
struct USBDeviceInfo {
	uint16		vendorID;
	uint16		productID;
	BString		vendorName;
	BString		productName;
	BString		serialNumber;
	BString		usbVersion;
	uint8		deviceClass;
	uint8		deviceSubclass;
	uint8		deviceProtocol;

	USBDeviceInfo()
		: vendorID(0), productID(0),
		  deviceClass(0), deviceSubclass(0), deviceProtocol(0)
	{}
};


// Driver information - encapsulates driver identification data.
// Groups the 3 driver-related fields for better organization.
struct DriverInfo {
	BString		name;
	BString		path;
	BString		version;
};


class WebcamDevice {
public:
						WebcamDevice(const media_node& node,
							const dormant_node_info& info);
						WebcamDevice(const dormant_node_info& info,
							status_t instantiateError);
						~WebcamDevice();

	// Device identification
	const char*			Name() const { return fName.String(); }
	const char*			DevicePath() const { return fDevicePath.String(); }

	// USB information (accessors delegate to fUSBInfo struct)
	uint16				VendorID() const { return fUSBInfo.vendorID; }
	uint16				ProductID() const { return fUSBInfo.productID; }
	const char*			VendorName() const { return fUSBInfo.vendorName.String(); }
	const char*			ProductName() const { return fUSBInfo.productName.String(); }
	const char*			SerialNumber() const { return fUSBInfo.serialNumber.String(); }
	const char*			USBVersion() const { return fUSBInfo.usbVersion.String(); }
	uint8				DeviceClass() const { return fUSBInfo.deviceClass; }
	uint8				DeviceSubclass() const { return fUSBInfo.deviceSubclass; }
	uint8				DeviceProtocol() const { return fUSBInfo.deviceProtocol; }
	const USBDeviceInfo& GetUSBInfo() const { return fUSBInfo; }

	// False for a camera that is not on USB, such as a laptop's built-in
	// PCIe camera: it has no USB or UVC descriptors, and its microphone is
	// the computer's own audio input.
	bool				IsUSBCamera() const { return fIsUSBCamera; }

	// Driver information (accessors delegate to fDriverInfo struct)
	const char*			DriverName() const { return fDriverInfo.name.String(); }
	const char*			DriverPath() const { return fDriverInfo.path.String(); }
	const char*			DriverVersion() const { return fDriverInfo.version.String(); }
	const DriverInfo&	GetDriverInfo() const { return fDriverInfo; }

	// Video capabilities
	bool				SupportsVideo() const { return fSupportsVideo; }
	const BObjectList<VideoFormat>&	SupportedFormats() const
							{ return fSupportedFormats; }
	VideoFormat			CurrentFormat() const { return fCurrentFormat; }
	void				UpdateActualResolution(int32 width, int32 height);
	void				SetRequestedFormat(const VideoFormat& format)
							{ fRequestedFormat = format; fHasRequestedFormat = true; }
	void				ClearRequestedFormat() { fHasRequestedFormat = false; }

	// USB bandwidth model (USB 2.0 high-speed isochronous).
	// A single-transaction endpoint carries at most 1024 bytes per
	// 125us microframe (~7.8 MB/s). Anything above needs a
	// high-bandwidth (mult 2/3) endpoint, which the UVC driver only
	// uses with WEBCAM_FORCE_HIGH_BANDWIDTH=1.
	static const uint32	kMaxSingleTransactionBytes = 1024;
	static float		RequiredMicroframeBytes(int32 width, int32 height,
							float fps, bool isMjpeg);
	static bool			FormatNeedsHighBandwidth(const VideoFormat& format);
	// Largest-area format fitting in a single-transaction endpoint,
	// or the smallest overall when none fits. NULL when no formats.
	const VideoFormat*	BestFittingFormat() const;

	// Audio capabilities
	bool				SupportsAudio() const { return fSupportsAudio; }
	float				AudioSampleRate() const { return fAudioSampleRate; }
	int32				AudioChannels() const { return fAudioChannels; }
	int32				AudioBitsPerSample() const { return fAudioBitsPerSample; }

	// Media Kit information
	bool				IsRegisteredWithMediaKit() const
							{ return fMediaNodeID >= 0; }
	int32				MediaNodeID() const { return fMediaNodeID; }
	const media_node&	MediaNode() const { return fMediaNode; }
	bool				IsNodeInstantiated() const { return fNodeInstantiated; }
	status_t			InstantiateError() const { return fInstantiateError; }
	const dormant_node_info& DormantInfo() const { return fDormantInfo; }
	void				MarkNodeReleased() { fNodeInstantiated = false; }

	// Capture control.
	// frameMessage / audioLevelMessage are the BMessage 'what' codes posted
	// to 'target' for each video frame and audio level update. Defaults keep
	// backward compatibility; override to integrate with a custom protocol.
	status_t			StartCapture(BLooper* target,
							uint32 frameMessage = MSG_WEBCAM_FRAME,
							uint32 audioLevelMessage = MSG_WEBCAM_AUDIO_LEVEL);
	void				StopCapture();
	bool				IsCapturing() const { return fIsCapturing; }

	// Audio source selection (-1 = auto, 0 = none, >0 = specific node ID)
	void				SetAudioNodeID(int32 nodeID) { fAudioNodeID = nodeID; }
	int32				AudioNodeID() const { return fAudioNodeID; }

	// Route captured audio to a sink (recorder, encoder, ...). Safe to call
	// before or during capture; ignored if there is no active audio consumer.
	void				SetAudioSink(AudioSink* sink);
	void				ClearAudioSink();

	// Frame access (for MCP server)
	BBitmap*			GetCurrentFrame() const;
	VideoConsumer*		GetVideoConsumer() const { return fVideoConsumer; }

	// Capture statistics
	uint32				FramesCaptured() const;
	uint32				FramesDropped() const;
	float				CurrentFPS() const;

	// Information gathering
	status_t			GatherDeviceInfo();

	// USB Video Class information (parsed from USB descriptors)
	const USBVideoInfo&	GetUSBVideoInfo() const { return fUSBVideoInfo; }
	status_t			ParseUSBDescriptors();

	// Driver diagnostics (for debugging driver issues)
	const char*			GetDriverWarnings() const { return fDriverWarnings.String(); }
	bool				HasDriverWarnings() const { return fDriverWarnings.Length() > 0; }
	const char*			GetFormatNegotiationLog() const { return fFormatNegotiationLog.String(); }

private:
	void				_AddDriverWarning(const char* warning);
	void				_LogFormatNegotiation(const char* message);
	void				_DetectConnection();
	void				_GatherUSBInfo();
	void				_GatherDriverInfo();
	void				_GatherVideoFormats();
	void				_GatherAudioInfo();

	status_t			_SetupVideoConnection();
	status_t			_SetupAudioConnection();
	void				_TeardownConnections();

	// roster->Connect() wrapped in a timeout thread so a frozen producer can't
	// hang StartCapture (holding fCaptureLock) forever. Results land in a heap
	// struct on timeout, never the caller's output/input, so a wedged Connect
	// can't corrupt them.
	status_t			_ConnectWithTimeout(BMediaRoster* roster,
							const media_source& source,
							const media_destination& destination,
							media_format* format, media_output* output,
							media_input* input, bigtime_t timeout = 8000000);

	// Device identification
	BString				fName;
	BString				fDevicePath;

	// USB information (consolidated into struct)
	USBDeviceInfo		fUSBInfo;

	// Driver information (consolidated into struct)
	DriverInfo			fDriverInfo;

	// Video capabilities
	bool				fSupportsVideo;
	BObjectList<VideoFormat> fSupportedFormats;
	VideoFormat			fCurrentFormat;
	VideoFormat			fRequestedFormat;
	bool				fHasRequestedFormat;

	// Audio capabilities
	bool				fSupportsAudio;
	float				fAudioSampleRate;
	int32				fAudioChannels;
	int32				fAudioBitsPerSample;

	// Media Kit - Producer
	media_node			fMediaNode;
	int32				fMediaNodeID;
	dormant_node_info	fDormantInfo;
	bool				fNodeInstantiated;
	status_t			fInstantiateError;

	// Media Kit - Consumers
	VideoConsumer*		fVideoConsumer;
	AudioConsumer*		fAudioConsumer;

	// Media Kit - Connections
	media_output		fVideoOutput;
	media_input			fVideoInput;
	media_output		fAudioOutput;
	media_input			fAudioInput;
	bool				fVideoConnected;
	bool				fAudioConnected;
	media_node			fAudioProducerNode;
	bool				fAudioProducerInstantiated;
	bool				fAudioProducerStarted;
	bool				fAudioProducerReferenced;
							// we hold a reference to fAudioProducerNode
							// (GetNodeFor(), GetAudioInput()) to release
							// a live node (the camera's USB audio input)
							// this device started and stops

	// Capture state
	bool				fIsCapturing;
	BLooper*			fTarget;
	uint32				fFrameMessage;		// posted per video frame
	uint32				fAudioLevelMessage;	// posted per audio level update
	bool				fUsedLiveNode;	// True if we used an existing live node
	bool				fConnectAborting;	// a Connect timed out; skip the rest
	bool				fDeviceStalled;		// a StartCapture timed out with a
											// worker still wedged in the driver;
											// refuse further starts (which would
											// re-instantiate a node concurrently
											// on the same USB device -> kernel
											// race) until re-enumeration
	int32				fAudioNodeID;	// -1=auto, 0=none, >0=specific node
	bool				fIsUSBCamera;
	mutable BLocker		fCaptureLock;	// Protects consumer pointers during capture/stop

	// USB Video Class descriptor info
	USBVideoInfo		fUSBVideoInfo;

	// Driver diagnostics
	BString				fDriverWarnings;
	BString				fFormatNegotiationLog;
};

#endif // WEBCAM_DEVICE_H
