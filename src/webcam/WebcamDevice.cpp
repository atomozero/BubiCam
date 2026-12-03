/*
 * BubiCam - Webcam Driver Tester for Haiku OS
 * Copyright (c) 2024 BubiCam Contributors
 * MIT License
 */

#include "WebcamDevice.h"
#include "VideoConsumer.h"
#include "AudioConsumer.h"

// Logging macros using centralized ErrorUtils
#define LOG_MODULE "WebcamDevice"
#include "ErrorUtils.h"

#include <Autolock.h>
#include <MediaRoster.h>
#include <MediaFormats.h>
#include <TimeSource.h>
#include <Buffer.h>
#include <BufferGroup.h>
#include <ParameterWeb.h>
#include <Path.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <USBKit.h>

#include <OS.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>


// Helper: call roster->InstantiateDormantNode() in a thread with a timeout.
// Instantiating a broken media add-on runs the driver's node constructor and
// NodeRegistered() and can hang forever; without a bound StartCapture would
// hold fCaptureLock indefinitely and wedge every later StopCapture. On timeout
// the worker keeps ownership of the heap struct (and writes only into it, never
// the caller's node), so there is no stack/member corruption if the driver
// unblocks later; a truly frozen driver leaks one struct + one thread, exactly
// like StopNodeWithTimeout.
struct InstantiateNodeData {
	BMediaRoster*		roster;
	dormant_node_info	info;
	uint32				flags;
	media_node			node;
	status_t			result;
	volatile bool		done;
	bool				callerOwns;
};

static int32
_InstantiateNodeThread(void* data)
{
	InstantiateNodeData* d = static_cast<InstantiateNodeData*>(data);
	d->result = d->roster->InstantiateDormantNode(d->info, &d->node, d->flags);
	d->done = true;
	if (!d->callerOwns)
		delete d;
	return 0;
}

static status_t
InstantiateDormantNodeWithTimeout(BMediaRoster* roster,
	const dormant_node_info& info, media_node* outNode, uint32 flags,
	bigtime_t timeout = 15000000)
{
	InstantiateNodeData* data = new InstantiateNodeData();
	data->roster = roster;
	data->info = info;
	data->flags = flags;
	data->result = B_ERROR;
	data->done = false;
	data->callerOwns = true;

	thread_id tid = spawn_thread(_InstantiateNodeThread, "instantiate_node",
		B_NORMAL_PRIORITY, data);
	if (tid < 0) {
		delete data;
		return roster->InstantiateDormantNode(info, outNode, flags);  // fallback
	}

	resume_thread(tid);

	bigtime_t deadline = system_time() + timeout;
	while (!data->done && system_time() < deadline)
		snooze(50000);  // 50ms poll

	if (data->done) {
		*outNode = data->node;
		status_t result = data->result;
		wait_for_thread(tid, NULL);
		delete data;
		return result;
	}

	// Timed out - hand ownership to the worker thread so it cleans up itself.
	data->callerOwns = false;
	fprintf(stderr, "WebcamDevice: InstantiateDormantNode timed out after %.1f s\n",
		timeout / 1000000.0);
	return B_TIMED_OUT;
}


// Helper: run roster->PrerollNode()/StartNode() in a thread with a timeout, so a
// frozen producer can't hang StartCapture (holding fCaptureLock) forever. Same
// heap-safe abandon-on-timeout ownership handoff as StopNodeWithTimeout.
struct StartNodeData {
	BMediaRoster*	roster;
	media_node		node;
	bigtime_t		startTime;
	bool			preroll;	// true = PrerollNode, false = StartNode
	status_t		result;
	volatile bool	done;
	bool			callerOwns;
};

static int32
_StartNodeThread(void* data)
{
	StartNodeData* d = static_cast<StartNodeData*>(data);
	d->result = d->preroll ? d->roster->PrerollNode(d->node)
		: d->roster->StartNode(d->node, d->startTime);
	d->done = true;
	if (!d->callerOwns)
		delete d;
	return 0;
}

static status_t
_NodeStartWithTimeout(BMediaRoster* roster, const media_node& node,
	bigtime_t startTime, bool preroll, bigtime_t timeout = 5000000)
{
	StartNodeData* data = new StartNodeData();
	data->roster = roster;
	data->node = node;
	data->startTime = startTime;
	data->preroll = preroll;
	data->result = B_ERROR;
	data->done = false;
	data->callerOwns = true;

	thread_id tid = spawn_thread(_StartNodeThread,
		preroll ? "preroll_node" : "start_node", B_NORMAL_PRIORITY, data);
	if (tid < 0) {
		delete data;
		return preroll ? roster->PrerollNode(node)
			: roster->StartNode(node, startTime);
	}
	resume_thread(tid);

	bigtime_t deadline = system_time() + timeout;
	while (!data->done && system_time() < deadline)
		snooze(50000);

	if (data->done) {
		status_t result = data->result;
		wait_for_thread(tid, NULL);
		delete data;
		return result;
	}

	data->callerOwns = false;
	fprintf(stderr, "WebcamDevice: %s timed out after %.1f s\n",
		preroll ? "PrerollNode" : "StartNode", timeout / 1000000.0);
	return B_TIMED_OUT;
}


// Worker for _ConnectWithTimeout: results land in the heap struct, never the
// caller's media_output/media_input, so an abandoned (timed-out) Connect can't
// corrupt the caller's members after it has returned.
struct ConnectData {
	BMediaRoster*		roster;
	media_source		source;
	media_destination	destination;
	media_format		format;
	media_output		output;
	media_input			input;
	status_t			result;
	volatile bool		done;
	bool				callerOwns;
};

static int32
_ConnectThread(void* data)
{
	ConnectData* d = static_cast<ConnectData*>(data);
	d->result = d->roster->Connect(d->source, d->destination, &d->format,
		&d->output, &d->input);
	d->done = true;
	if (!d->callerOwns)
		delete d;
	return 0;
}


status_t
WebcamDevice::_ConnectWithTimeout(BMediaRoster* roster,
	const media_source& source, const media_destination& destination,
	media_format* format, media_output* output, media_input* input,
	bigtime_t timeout)
{
	// Once one Connect wedged, short-circuit the rest of the retry loop instead
	// of spawning another worker onto the same frozen producer.
	if (fConnectAborting)
		return B_TIMED_OUT;

	ConnectData* data = new ConnectData();
	data->roster = roster;
	data->source = source;
	data->destination = destination;
	data->format = *format;
	data->result = B_ERROR;
	data->done = false;
	data->callerOwns = true;

	thread_id tid = spawn_thread(_ConnectThread, "media_connect",
		B_NORMAL_PRIORITY, data);
	if (tid < 0) {
		delete data;
		return roster->Connect(source, destination, format, output, input);
	}
	resume_thread(tid);

	bigtime_t deadline = system_time() + timeout;
	while (!data->done && system_time() < deadline)
		snooze(50000);

	if (data->done) {
		*format = data->format;
		*output = data->output;
		*input = data->input;
		status_t result = data->result;
		wait_for_thread(tid, NULL);
		delete data;
		return result;
	}

	// Timed out: hand the heap struct to the worker (which is stuck in the
	// driver). We do NOT touch *output/*input, so the caller's members are
	// untouched, and we set fConnectAborting so later attempts don't spawn more.
	data->callerOwns = false;
	fConnectAborting = true;
	fprintf(stderr, "WebcamDevice: Connect timed out after %.1f s\n",
		timeout / 1000000.0);
	return B_TIMED_OUT;
}


// Helper: call roster->StopNode() in a thread with a 3-second timeout.
// Returns B_TIMED_OUT if the call doesn't complete in time.
struct StopNodeData {
	BMediaRoster*	roster;
	media_node		node;
	volatile bool	done;
	bool			callerOwns;  // true = caller deletes, false = thread deletes
};

static int32
_StopNodeThread(void* data)
{
	StopNodeData* snd = static_cast<StopNodeData*>(data);
	snd->roster->StopNode(snd->node, 0, true);
	snd->done = true;
	// If caller timed out, we own the data and must clean up
	if (!snd->callerOwns)
		delete snd;
	return 0;
}

static status_t
StopNodeWithTimeout(BMediaRoster* roster, const media_node& node,
	bigtime_t timeout = 3000000)
{
	// Heap-allocate to avoid stack corruption if the thread outlives us
	StopNodeData* data = new StopNodeData();
	data->roster = roster;
	data->node = node;
	data->done = false;
	data->callerOwns = true;

	thread_id tid = spawn_thread(_StopNodeThread, "stop_node",
		B_NORMAL_PRIORITY, data);
	if (tid < 0) {
		delete data;
		return roster->StopNode(node, 0, true);  // fallback
	}

	resume_thread(tid);

	bigtime_t deadline = system_time() + timeout;
	while (!data->done && system_time() < deadline)
		snooze(50000);  // 50ms poll

	if (data->done) {
		status_t exitValue;
		wait_for_thread(tid, &exitValue);
		delete data;
		return B_OK;
	}

	// Timed out - hand ownership to the thread so it can clean up
	data->callerOwns = false;
	fprintf(stderr, "WebcamDevice: StopNode timed out after %.1f s\n",
		timeout / 1000000.0);
	return B_TIMED_OUT;
}


// Helper: set colorSpace string from negotiated media_format
static void
_SetColorSpaceFromFormat(VideoFormat& vf, const media_format& format)
{
	if (format.type == B_MEDIA_ENCODED_VIDEO) {
		strlcpy(vf.colorSpace, "MJPEG", sizeof(vf.colorSpace));
	} else if (format.type == B_MEDIA_RAW_VIDEO) {
		switch (format.u.raw_video.display.format) {
			case B_RGB32:
			case B_RGBA32:
				strlcpy(vf.colorSpace, "RGB32", sizeof(vf.colorSpace));
				break;
			case B_RGB24:
				strlcpy(vf.colorSpace, "RGB24", sizeof(vf.colorSpace));
				break;
			case B_RGB16:
				strlcpy(vf.colorSpace, "RGB16", sizeof(vf.colorSpace));
				break;
			case B_YCbCr422:
				strlcpy(vf.colorSpace, "YCbCr422", sizeof(vf.colorSpace));
				break;
			case B_YCbCr420:
				strlcpy(vf.colorSpace, "YCbCr420", sizeof(vf.colorSpace));
				break;
			case B_YUV422:
				strlcpy(vf.colorSpace, "YUV422", sizeof(vf.colorSpace));
				break;
			case B_YUV420:
				strlcpy(vf.colorSpace, "YUV420", sizeof(vf.colorSpace));
				break;
			default:
				strlcpy(vf.colorSpace, ColorSpaceName(format.u.raw_video.display.format),
					sizeof(vf.colorSpace));
				break;
		}
	} else {
		strlcpy(vf.colorSpace, "Unknown", sizeof(vf.colorSpace));
	}
}


// Timing constants for media operations (in microseconds)
// Start delay gives driver time to initialize before first frame
const bigtime_t kMediaStartDelay = 100000;		// 100ms
// Wait time after seek to allow driver to stabilize
const bigtime_t kPostSeekDelay = 50000;			// 50ms
// Drain time before stopping nodes - allows the EHCI isochronous finish
// thread to complete pending USB transfers, preventing a kernel GPF in
// EHCI::FinishIsochronousTransfers (Haiku bug in hrev59722+)
const bigtime_t kIsochronousDrainDelay = 500000;	// 500ms (increased from 200ms)
// Settle time after full teardown - gives the USB stack time to destroy
// isochronous pipes and reconfigure endpoints before a new connection.
// Without this delay, rapid stop->start cycles can trigger a kernel panic:
// "PANIC: USB object did not become idle!" in IsochronousPipe::~IsochronousPipe
// (Haiku kernel bug in ehci/usb stack, observed on hrev59722)
const bigtime_t kUSBSettleDelay = 1000000;		// 1 second

// Fallback resolution when driver reports invalid dimensions.
// 320x240 (QVGA) is universally supported by USB webcams.
const int32 kFallbackWidth = 320;
const int32 kFallbackHeight = 240;


WebcamDevice::WebcamDevice(const media_node& node, const dormant_node_info& info)
	:
	fSupportsVideo(true),
	fHasRequestedFormat(false),
	fSupportsAudio(false),
	fAudioSampleRate(0),
	fAudioChannels(0),
	fAudioBitsPerSample(0),
	fMediaNode(node),
	fMediaNodeID(node.node),
	fDormantInfo(info),
	fNodeInstantiated(true),
	fInstantiateError(B_OK),
	fVideoConsumer(NULL),
	fAudioConsumer(NULL),
	fVideoConnected(false),
	fAudioConnected(false),
	fAudioProducerNode(media_node()),
	fAudioProducerInstantiated(false),
	fAudioProducerStarted(false),
	fAudioProducerReferenced(false),
	fIsCapturing(false),
	fTarget(NULL),
	fFrameMessage(MSG_WEBCAM_FRAME),
	fAudioLevelMessage(MSG_WEBCAM_AUDIO_LEVEL),
	fUsedLiveNode(false),
	fConnectAborting(false),
	fDeviceStalled(false),
	fAudioNodeID(-1),
	fIsUSBCamera(true)
{
	fName = info.name;
	fSupportedFormats.MakeEmpty();

	fVideoOutput = media_output();
	fVideoInput = media_input();
	fAudioOutput = media_output();
	fAudioInput = media_input();
}


WebcamDevice::WebcamDevice(const dormant_node_info& info, status_t instantiateError)
	:
	fSupportsVideo(true),
	fHasRequestedFormat(false),
	fSupportsAudio(false),
	fAudioSampleRate(0),
	fAudioChannels(0),
	fAudioBitsPerSample(0),
	fMediaNodeID(-1),
	fDormantInfo(info),
	fNodeInstantiated(false),
	fInstantiateError(instantiateError),
	fVideoConsumer(NULL),
	fAudioConsumer(NULL),
	fVideoConnected(false),
	fAudioConnected(false),
	fAudioProducerNode(media_node()),
	fAudioProducerInstantiated(false),
	fAudioProducerStarted(false),
	fAudioProducerReferenced(false),
	fIsCapturing(false),
	fTarget(NULL),
	fFrameMessage(MSG_WEBCAM_FRAME),
	fAudioLevelMessage(MSG_WEBCAM_AUDIO_LEVEL),
	fUsedLiveNode(false),
	fConnectAborting(false),
	fDeviceStalled(false),
	fAudioNodeID(-1),
	fIsUSBCamera(true)
{
	fName = info.name;
	fSupportedFormats.MakeEmpty();

	fMediaNode = media_node();
	fVideoOutput = media_output();
	fVideoInput = media_input();
	fAudioOutput = media_output();
	fAudioInput = media_input();
}


WebcamDevice::~WebcamDevice()
{
	LOG_DEBUG("Destroying device '%s'", fName.String());

	// Stop capture if active
	if (fIsCapturing)
		StopCapture();

	// CRITICAL: Always ensure the node is released, even if StopCapture wasn't called
	// This handles cases where StartCapture() failed partway through
	_TeardownConnections();

	// Clean up formats
	for (int32 i = 0; i < fSupportedFormats.CountItems(); i++)
		delete fSupportedFormats.ItemAt(i);
	fSupportedFormats.MakeEmpty();
}


uint32
WebcamDevice::FramesCaptured() const
{
	// CRITICAL FIX: Copy pointer under lock, release lock, then use pointer.
	// This prevents deadlock with StopCapture which may be waiting for fTargetLock
	// while we hold fCaptureLock.
	VideoConsumer* consumer = NULL;
	{
		BAutolock lock(fCaptureLock);
		consumer = fVideoConsumer;
	}
	if (consumer != NULL)
		return consumer->FramesReceived();
	return 0;
}


uint32
WebcamDevice::FramesDropped() const
{
	VideoConsumer* consumer = NULL;
	{
		BAutolock lock(fCaptureLock);
		consumer = fVideoConsumer;
	}
	if (consumer != NULL)
		return consumer->FramesDropped();
	return 0;
}


float
WebcamDevice::CurrentFPS() const
{
	VideoConsumer* consumer = NULL;
	{
		BAutolock lock(fCaptureLock);
		consumer = fVideoConsumer;
	}
	if (consumer != NULL)
		return consumer->CurrentFPS();
	return 0.0f;
}


BBitmap*
WebcamDevice::GetCurrentFrame() const
{
	VideoConsumer* consumer = NULL;
	{
		BAutolock lock(fCaptureLock);
		consumer = fVideoConsumer;
	}
	if (consumer != NULL)
		return consumer->GetCurrentFrame();
	return NULL;
}


void
WebcamDevice::SetAudioSink(AudioSink* sink)
{
	AudioConsumer* consumer = NULL;
	{
		BAutolock lock(fCaptureLock);
		consumer = fAudioConsumer;
	}
	if (consumer != NULL)
		consumer->SetAudioSink(sink);
}


void
WebcamDevice::ClearAudioSink()
{
	AudioConsumer* consumer = NULL;
	{
		BAutolock lock(fCaptureLock);
		consumer = fAudioConsumer;
	}
	if (consumer != NULL)
		consumer->ClearAudioSink();
}


/*!	Reads "<width> <separator> <height>" from a size label: the separator is
	"x", "X" or the multiplication sign, with or without spaces around it.
*/
static bool
_ParseSize(const char* label, int* _width, int* _height)
{
	char* end;
	long width = strtol(label, &end, 10);
	if (end == label || width <= 0)
		return false;

	const char* next = end;
	while (*next == ' ')
		next++;
	if (*next == 'x' || *next == 'X')
		next++;
	else if (strncmp(next, "\xC3\x97", 2) == 0)
		next += 2;
	else
		return false;
	while (*next == ' ')
		next++;

	long height = strtol(next, &end, 10);
	if (end == next || height <= 0)
		return false;

	*_width = (int)width;
	*_height = (int)height;
	return true;
}


status_t
WebcamDevice::GatherDeviceInfo()
{
	_DetectConnection();
	_GatherUSBInfo();
	_GatherDriverInfo();
	_GatherVideoFormats();
	_GatherAudioInfo();

	// Parse USB descriptors to get actual supported formats. Not for a
	// camera that is not on USB: the parser takes the first USB video device
	// it finds, which would be some other camera, if any.
	if (fIsUSBCamera)
		ParseUSBDescriptors();

	return B_OK;
}


/*!	Tells USB cameras from others, such as the built-in PCIe camera of a
	MacBook. The Media Kit does not say which bus a node's device is on, but
	the USB webcam add-on names and describes every camera as a USB webcam
	("<vendor> USB Webcam"), as UVC drivers do; a camera whose flavor
	mentions neither USB nor UVC is taken as built-in. Unknown stays USB, as
	before.
*/
void
WebcamDevice::_DetectConnection()
{
	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL || fDormantInfo.addon <= 0)
		return;

	dormant_flavor_info flavorInfo;
	if (roster->GetDormantFlavorInfoFor(fDormantInfo, &flavorInfo) != B_OK)
		return;

	BString text(flavorInfo.name);
	text << " " << flavorInfo.info;
	fIsUSBCamera = text.IFindFirst("usb") >= 0 || text.IFindFirst("uvc") >= 0;
	LOG_DEBUG("'%s' is %s (\"%s\")", fName.String(),
		fIsUSBCamera ? "a USB camera" : "not on USB", flavorInfo.info);
}


status_t
WebcamDevice::ParseUSBDescriptors()
{
	// Find and parse USB video device descriptors
	// (FindAndParseUSBVideoDevice already logs the results via ErrorUtils)
	FindAndParseUSBVideoDevice(&fUSBVideoInfo);

	if (fUSBVideoInfo.found) {
		// Update our device info with USB info
		fUSBInfo.vendorID = fUSBVideoInfo.vendorID;
		fUSBInfo.productID = fUSBVideoInfo.productID;
		if (fUSBVideoInfo.vendorName.Length() > 0)
			fUSBInfo.vendorName = fUSBVideoInfo.vendorName;
		if (fUSBVideoInfo.productName.Length() > 0)
			fUSBInfo.productName = fUSBVideoInfo.productName;
		if (fUSBVideoInfo.serialNumber.Length() > 0)
			fUSBInfo.serialNumber = fUSBVideoInfo.serialNumber;

		// Clear existing formats
		for (int32 i = 0; i < fSupportedFormats.CountItems(); i++)
			delete fSupportedFormats.ItemAt(i);
		fSupportedFormats.MakeEmpty();

		// Populate fSupportedFormats for Format menu
		for (int32 f = 0; f < fUSBVideoInfo.formats.CountItems(); f++) {
			USBVideoFormat* usbFormat = fUSBVideoInfo.formats.ItemAt(f);
			if (usbFormat == NULL)
				continue;

			for (int32 fr = 0; fr < usbFormat->frames.CountItems(); fr++) {
				USBVideoFrame* frame = usbFormat->frames.ItemAt(fr);
				if (frame == NULL)
					continue;

				VideoFormat* vf = new VideoFormat();
				vf->width = frame->width;
				vf->height = frame->height;
				vf->frameRate = frame->defaultFrameRate;
				strncpy(vf->colorSpace, usbFormat->formatName.String(),
					sizeof(vf->colorSpace) - 1);
				vf->colorSpace[sizeof(vf->colorSpace) - 1] = '\0';
				fSupportedFormats.AddItem(vf);
			}
		}

		return B_OK;
	}

	return B_ENTRY_NOT_FOUND;
}


void
WebcamDevice::_GatherUSBInfo()
{
	if (!fIsUSBCamera) {
		// no USB identity to report: leave the IDs, class and version empty
		fUSBInfo.productName = fName;
		return;
	}

	// Set default values - USB enumeration requires a subclass of BUSBRoster
	// which is complex to set up for device matching. For now, we use
	// information from the media node name and driver path.
	if (fUSBInfo.vendorName.Length() == 0)
		fUSBInfo.vendorName = "Unknown";
	if (fUSBInfo.productName.Length() == 0)
		fUSBInfo.productName = fName;
	if (fUSBInfo.usbVersion.Length() == 0)
		fUSBInfo.usbVersion = "2.0";

	// Try to detect USB class from name
	if (fName.IFindFirst("uvc") >= 0 ||
		fName.IFindFirst("webcam") >= 0 ||
		fName.IFindFirst("camera") >= 0) {
		fUSBInfo.deviceClass = 0x0E;  // Video class
		fUSBInfo.deviceSubclass = 0x01;  // Video control
		fUSBInfo.deviceProtocol = 0x00;
	}
}


void
WebcamDevice::_GatherDriverInfo()
{
	// Try to determine driver information. Compare without case and spaces:
	// the node "FaceTime HD camera" is /dev/video/facetimehd.
	BString compactName(fName);
	compactName.ToLower().RemoveAll(" ");
	BDirectory devDir("/dev/video");
	if (devDir.InitCheck() == B_OK) {
		BEntry entry;
		while (devDir.GetNextEntry(&entry) == B_OK) {
			BPath path;
			entry.GetPath(&path);
			BString leaf(path.Leaf());
			leaf.ToLower();
			if (strstr(fName.String(), path.Leaf()) == NULL
				&& compactName.FindFirst(leaf) < 0) {
				continue;
			}
			fDriverInfo.path = path.Path();
			// a driver publishes its devices in a directory of its own name
			BDirectory driverDir(&entry);
			BEntry device;
			if (driverDir.InitCheck() == B_OK
				&& driverDir.GetNextEntry(&device) == B_OK) {
				BPath devicePath;
				device.GetPath(&devicePath);
				fDriverInfo.path = devicePath.Path();
			}
			break;
		}
	}

	// Driver name from dormant info
	fDriverInfo.name = fDormantInfo.addon > 0 ?
		"Media Add-on" : "Built-in";

	// Try to get driver version
	BPath addonsPath;
	if (find_directory(B_SYSTEM_ADDONS_DIRECTORY, &addonsPath) == B_OK) {
		addonsPath.Append("media");
		fDriverInfo.version = "Unknown";
	}

	// Look for UVC driver
	if (fName.IFindFirst("uvc") >= 0 ||
		fName.IFindFirst("usb video") >= 0) {
		fDriverInfo.name = "usb_webcam (UVC)";
	} else if (!fIsUSBCamera && fDriverInfo.path.Length() > 0) {
		// the kernel driver's name: /dev/video/<driver>/<n>
		BPath path(fDriverInfo.path.String());
		BPath parent;
		if (path.GetParent(&parent) == B_OK
			&& strcmp(parent.Path(), "/dev/video") != 0)
			fDriverInfo.name.SetToFormat("Media Add-on, driver %s", parent.Leaf());
	}
}


void
WebcamDevice::_GatherVideoFormats()
{
	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL)
		return;

	// IMPORTANT: GetParameterWebFor only works on instantiated (non-dormant) nodes
	if (!fNodeInstantiated)
		return;

	BParameterWeb* web = NULL;
	status_t webStatus = roster->GetParameterWebFor(fMediaNode, &web);
	if (webStatus == B_OK && web != NULL) {
		for (int32 i = 0; i < web->CountParameters(); i++) {
			BParameter* param = web->ParameterAt(i);
			if (param == NULL)
				continue;

			// Look for Resolution parameter
			BString paramName = param->Name();
			// ("Picture size": the FaceTime HD camera's add-on)
			if (paramName.IFindFirst("Resolution") >= 0 ||
				paramName.IFindFirst("Frame Size") >= 0 ||
				paramName.IFindFirst("Picture size") >= 0) {
				BDiscreteParameter* discrete = dynamic_cast<BDiscreteParameter*>(param);
				if (discrete != NULL && discrete->CountItems() > 0) {
					// Clear existing formats and use the driver's list
					for (int32 j = 0; j < fSupportedFormats.CountItems(); j++)
						delete fSupportedFormats.ItemAt(j);
					fSupportedFormats.MakeEmpty();

					for (int32 j = 0; j < discrete->CountItems(); j++) {
						const char* itemName = discrete->ItemNameAt(j);
						if (itemName == NULL || itemName[0] == '\0')
							continue;

						// Parse resolution from item name (e.g., "640x480",
						// "640 x 480" or "640 \xC3\x97 480 (VGA)")
						int width = 0, height = 0;
						if (_ParseSize(itemName, &width, &height)) {
							VideoFormat* vf = new VideoFormat();
							vf->width = width;
							vf->height = height;
							vf->frameRate = 30.0f;
							// Will be filled with actual format after connection
							vf->colorSpace[0] = '\0';
							fSupportedFormats.AddItem(vf);
						}
					}
				}
			}
		}
		delete web;
	}

	// Fallback: if ParameterWeb didn't give us formats, try GetFreeOutputsFor
	if (fSupportedFormats.CountItems() == 0) {
		int32 cookie = 0;
		media_output output;
		status_t status = roster->GetFreeOutputsFor(fMediaNode, &output, 1, &cookie,
			B_MEDIA_RAW_VIDEO);
		if (status == B_OK && cookie > 0) {
			media_format format = output.format;
			if (format.type == B_MEDIA_RAW_VIDEO) {
				VideoFormat* vf = new VideoFormat();
				vf->width = format.u.raw_video.display.line_width;
				vf->height = format.u.raw_video.display.line_count;
				vf->frameRate = format.u.raw_video.field_rate;

				switch (format.u.raw_video.display.format) {
					case B_RGB32:
						strlcpy(vf->colorSpace, "RGB32", sizeof(vf->colorSpace));
						break;
					case B_RGB24:
						strlcpy(vf->colorSpace, "RGB24", sizeof(vf->colorSpace));
						break;
					case B_RGB16:
						strlcpy(vf->colorSpace, "RGB16", sizeof(vf->colorSpace));
						break;
					case B_YCbCr422:
						strlcpy(vf->colorSpace, "YCbCr422", sizeof(vf->colorSpace));
						break;
					case B_YCbCr420:
						strlcpy(vf->colorSpace, "YCbCr420", sizeof(vf->colorSpace));
						break;
					default:
						strlcpy(vf->colorSpace, "Unknown", sizeof(vf->colorSpace));
				}

				fSupportedFormats.AddItem(vf);
				fCurrentFormat = *vf;
			}
		}
	}
}


void
WebcamDevice::_GatherAudioInfo()
{
	if (!fNodeInstantiated)
		return;

	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL)
		return;

	// Check if node has audio output
	int32 outputCount = 0;
	media_output outputs[10];
	status_t status = roster->GetFreeOutputsFor(fMediaNode, outputs, 10,
		&outputCount, B_MEDIA_RAW_AUDIO);

	if (status == B_OK && outputCount > 0) {
		fSupportsAudio = true;

		media_format format = outputs[0].format;
		if (format.type == B_MEDIA_RAW_AUDIO) {
			fAudioSampleRate = format.u.raw_audio.frame_rate;
			fAudioChannels = format.u.raw_audio.channel_count;

			switch (format.u.raw_audio.format) {
				case media_raw_audio_format::B_AUDIO_UCHAR:
					fAudioBitsPerSample = 8;
					break;
				case media_raw_audio_format::B_AUDIO_SHORT:
					fAudioBitsPerSample = 16;
					break;
				case media_raw_audio_format::B_AUDIO_INT:
					fAudioBitsPerSample = 32;
					break;
				case media_raw_audio_format::B_AUDIO_FLOAT:
					// AudioConsumer converts float to 16-bit PCM before
					// sending to recorder, so report 16-bit here
					fAudioBitsPerSample = 16;
					break;
				default:
					fAudioBitsPerSample = 16;
			}
		}
	}
}


status_t
WebcamDevice::StartCapture(BLooper* target, uint32 frameMessage,
	uint32 audioLevelMessage)
{
	LOG_INFO("Starting capture for '%s'", fName.String());

	BAutolock startLock(fCaptureLock);

	if (fIsCapturing) {
		LOG_WARNING("Already capturing");
		return B_BUSY;
	}

	// A previous start timed out with a worker still wedged inside the driver
	// (Instantiate/Connect/StartNode). Re-instantiating a node now would open a
	// second context on the same USB hardware concurrently with that worker,
	// which the Haiku USB stack does not tolerate (kernel race). Refuse until the
	// device is re-enumerated (which builds a fresh, un-stalled WebcamDevice).
	if (fDeviceStalled) {
		LOG_WARNING("Device stalled by a prior start timeout; refresh to retry");
		return B_TIMED_OUT;
	}

	fTarget = target;
	fFrameMessage = frameMessage;
	fAudioLevelMessage = audioLevelMessage;
	fUsedLiveNode = false;

	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL) {
		LOG_ERROR("BMediaRoster not available");
		return B_ERROR;
	}

	status_t status;

	// Use the node the media_addon_server already made for this camera, if
	// there is one. It makes a node for every physical input, at startup and
	// (on newer systems) also for a device that appears later, and a camera
	// add-on usually allows only one: instantiating a second one then fails,
	// and the Media Kit reports every such failure as B_NAME_NOT_FOUND.
	if (!fNodeInstantiated) {
		media_node_id liveID = -1;
		int32 liveCount = 1;
		if (roster->GetInstancesFor(fDormantInfo.addon, fDormantInfo.flavor_id,
				&liveID, &liveCount) == B_OK && liveCount > 0
			&& roster->GetNodeFor(liveID, &fMediaNode) == B_OK) {
			// GetNodeFor() took a reference, which StopCapture() returns
			fNodeInstantiated = true;
			fMediaNodeID = fMediaNode.node;
			fUsedLiveNode = true;
			LOG_INFO("Using the existing node of '%s', ID=%d",
				fDormantInfo.name, (int)fMediaNodeID);
		}
	}

	// Instantiate node if needed
	if (!fNodeInstantiated) {
		LOG_DEBUG("Instantiating node '%s'", fDormantInfo.name);

		status = InstantiateDormantNodeWithTimeout(roster, fDormantInfo,
			&fMediaNode, 0);
		// Only try the (slower) global flavor on a real error. On a timeout the
		// driver is wedged, so retrying just spawns a second hung instantiate.
		if (status != B_OK && status != B_TIMED_OUT) {
			status = InstantiateDormantNodeWithTimeout(roster, fDormantInfo,
				&fMediaNode, B_FLAVOR_IS_GLOBAL);
		}

		if (status != B_OK) {
			LOG_ERROR("Failed to instantiate node: %s", strerror(status));
			// A timed-out instantiate leaves a worker wedged in the driver; stall
			// the device so the next start can't spawn a concurrent instantiate.
			if (status == B_TIMED_OUT)
				fDeviceStalled = true;
			return status;
		}
		fNodeInstantiated = true;
		fMediaNodeID = fMediaNode.node;
		fUsedLiveNode = false;
		LOG_DEBUG("Node instantiated, ID=%d", fMediaNodeID);
	}

	// Set up video connection
	fConnectAborting = false;
	status = _SetupVideoConnection();
	if (status == B_TIMED_OUT) {
		// A Connect wedged in a frozen driver; its worker may still call our
		// consumer's Connected() later. Leak the half-built connection (consumer
		// + node) rather than tear it down under a live worker (use-after-free).
		// Clear fNodeInstantiated so the next StartCapture starts fresh.
		LOG_ERROR("Video connect timed out; leaking connection state");
		fDeviceStalled = true;
		fVideoConsumer = NULL;
		fVideoConnected = false;
		fNodeInstantiated = false;
		fUsedLiveNode = false;
		return status;
	}
	if (status != B_OK) {
		LOG_ERROR("Video connection failed: %s", strerror(status));
		_TeardownConnections();
		return status;
	}

	// Set up audio if not disabled by user
	if (fAudioNodeID != 0) {
		status = _SetupAudioConnection();
		if (status == B_OK) {
			fSupportsAudio = true;
			LOG_INFO("Audio connection established");
		} else {
			LOG_INFO("Audio not available: %s", strerror(status));
		}
	} else {
		LOG_DEBUG("Audio disabled by user");
	}

	// Get the time source
	media_node timeSource;
	status = roster->GetTimeSource(&timeSource);
	if (status != B_OK) {
		LOG_ERROR("Failed to get time source: %s", strerror(status));
		_TeardownConnections();
		return status;
	}

	// Set time source for all nodes
	roster->SetTimeSourceFor(fMediaNode.node, timeSource.node);
	if (fVideoConsumer != NULL)
		roster->SetTimeSourceFor(fVideoConsumer->Node().node, timeSource.node);
	if (fAudioProducerInstantiated)
		roster->SetTimeSourceFor(fAudioProducerNode.node, timeSource.node);
	if (fAudioConsumer != NULL)
		roster->SetTimeSourceFor(fAudioConsumer->Node().node, timeSource.node);

	// Get performance time with sanity check.
	// Some drivers trigger "performance time too large" in RealTimeFor()
	// when the time source returns an invalid value. Use real_time_clock_usecs()
	// as a fallback if the time source seems off.
	BTimeSource* ts = roster->MakeTimeSourceFor(timeSource);
	bigtime_t realNow = BTimeSource::RealTime();
	bigtime_t performanceNow;

	if (ts != NULL) {
		performanceNow = ts->Now();
		ts->Release();
	} else {
		LOG_WARNING("MakeTimeSourceFor returned NULL, using real time");
		performanceNow = 0;  // Will trigger fallback below
	}

	bigtime_t startTime;
	if (performanceNow <= 0 || performanceNow > realNow * 2) {
		// Time source is not synced or returning bogus values
		LOG_WARNING("Time source returned suspect value %lld, using real time %lld",
			performanceNow, realNow);
		startTime = realNow + kMediaStartDelay;
	} else {
		startTime = performanceNow + kMediaStartDelay;
	}

	// Preroll and start the producer with timeouts so a frozen driver can't hang
	// here holding fCaptureLock.
	status_t prerollStatus = _NodeStartWithTimeout(roster, fMediaNode, 0, true);
	snooze(kPostSeekDelay);

	status = _NodeStartWithTimeout(roster, fMediaNode, startTime, false);
	if (prerollStatus == B_TIMED_OUT || status == B_TIMED_OUT) {
		// A worker is wedged prerolling/starting the producer. We cannot tear the
		// connection down (StopNode/Disconnect would race that live worker on the
		// same node), so leak it and stall the device - the next start must not
		// re-instantiate a concurrent context on this USB hardware.
		LOG_ERROR("Producer start timed out; leaking connection and stalling device");
		fDeviceStalled = true;
		fVideoConsumer = NULL;
		fVideoConnected = false;
		fNodeInstantiated = false;
		fUsedLiveNode = false;
		return B_TIMED_OUT;
	}
	if (status != B_OK) {
		LOG_WARNING("StartNode returned: %s (continuing anyway)", strerror(status));
	}

	if (fVideoConsumer != NULL) {
		status = roster->StartNode(fVideoConsumer->Node(), startTime);
		if (status != B_OK)
			LOG_WARNING("Video consumer start failed: %s", strerror(status));
	}

	if (fAudioProducerInstantiated || fAudioProducerStarted) {
		status = _NodeStartWithTimeout(roster, fAudioProducerNode, startTime, false);
		if (status != B_OK)
			LOG_WARNING("Audio producer start failed: %s", strerror(status));
		else
			LOG_INFO("Audio producer node started");
	}

	if (fAudioConsumer != NULL) {
		status = roster->StartNode(fAudioConsumer->Node(), startTime);
		if (status != B_OK)
			LOG_DEBUG("Audio consumer start failed: %s", strerror(status));
	}

	fIsCapturing = true;

	// Refresh formats now that ParameterWeb is available
	_GatherVideoFormats();

	LOG_INFO("Capture started successfully");
	return B_OK;
}


void
WebcamDevice::StopCapture()
{
	// Acquire lock to prevent overlap with StartCapture
	BAutolock stopLock(fCaptureLock);

	if (!fIsCapturing)
		return;

	LOG_INFO("Stopping capture");

	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL) {
		LOG_WARNING("BMediaRoster is NULL during cleanup");
		fIsCapturing = false;
		fTarget = NULL;
		return;
	}

	// Local variables to hold consumer data for cleanup
	VideoConsumer* videoConsumer = NULL;
	AudioConsumer* audioConsumer = NULL;
	media_node videoConsumerNode = {};
	media_node audioConsumerNode = {};
	media_node producerNode = {};
	bool wasVideoConnected = false;
	bool wasAudioConnected = false;
	bool nodeWasInstantiated = false;
	bool usedLiveNode = false;
	media_output videoOutput = {};
	media_input videoInput = {};
	media_output audioOutput = {};
	media_input audioInput = {};

	// CRITICAL FIX: Two-phase cleanup to prevent deadlock.
	// Phase 1: Copy pointers and clear members under lock
	// Phase 2: Call SetTarget() OUTSIDE lock to avoid deadlock with PostMessage

	// Phase 1: Copy and clear state (already under fCaptureLock from caller)
	videoConsumer = fVideoConsumer;
	audioConsumer = fAudioConsumer;

	// Get node info while we have valid pointers
	if (videoConsumer != NULL) {
		videoConsumerNode = videoConsumer->Node();
	}
	if (audioConsumer != NULL) {
		audioConsumerNode = audioConsumer->Node();
	}

	// Save state for cleanup
	producerNode = fMediaNode;
	wasVideoConnected = fVideoConnected;
	wasAudioConnected = fAudioConnected;
	nodeWasInstantiated = fNodeInstantiated;
	usedLiveNode = fUsedLiveNode;
	videoOutput = fVideoOutput;
	videoInput = fVideoInput;
	audioOutput = fAudioOutput;
	audioInput = fAudioInput;

	// Save audio producer state
	media_node audioProducerNode = fAudioProducerNode;
	bool hadAudioProducer = fAudioProducerInstantiated;
	bool startedAudioProducer = fAudioProducerStarted;
	bool referencedAudioProducer = fAudioProducerReferenced;

	// Clear member pointers FIRST - this prevents any new messages from being
	// processed that reference these consumers
	fIsCapturing = false;
	fVideoConsumer = NULL;
	fAudioConsumer = NULL;
	fVideoConnected = false;
	fAudioConnected = false;
	fAudioProducerNode = media_node();
	fAudioProducerInstantiated = false;
	fAudioProducerStarted = false;
	fAudioProducerReferenced = false;

	// Release lock before blocking operations (SetTarget, StopNode, etc.)
	stopLock.Unlock();

	// Phase 2: Tell consumers to stop sending messages OUTSIDE lock.
	// This is safe because we've already cleared member pointers, so no other
	// code path can access these consumers. SetTarget(NULL) may briefly block
	// on fTargetLock, but won't cause deadlock since we don't hold fCaptureLock.
	if (videoConsumer != NULL) {
		videoConsumer->SetTarget(NULL);
	}
	if (audioConsumer != NULL) {
		audioConsumer->SetTarget(NULL);
	}

	// Allow EHCI isochronous finish thread to drain pending USB transfers
	// before stopping nodes. Without this delay, stopping the producer while
	// isochronous TDs are still queued can trigger a kernel GPF in
	// EHCI::FinishIsochronousTransfers (use-after-free of iTD).
	snooze(kIsochronousDrainDelay);

	// Stop nodes with timeout to prevent hanging on frozen drivers. Capture
	// whether the PRODUCER stops timed out: if a StopNode worker is still stuck
	// inside a frozen driver on that node, running Disconnect/ReleaseNode on the
	// same node concurrently risks a use-after-free in media_addon_server, so we
	// skip those and leak the wedged node instead.
	status_t producerStop = B_OK;
	status_t audioProducerStop = B_OK;
	if (nodeWasInstantiated)
		producerStop = StopNodeWithTimeout(roster, producerNode);
	if (hadAudioProducer || startedAudioProducer)
		audioProducerStop = StopNodeWithTimeout(roster, audioProducerNode);
	if (videoConsumerNode.node > 0)
		StopNodeWithTimeout(roster, videoConsumerNode);
	if (audioConsumerNode.node > 0)
		StopNodeWithTimeout(roster, audioConsumerNode);

	// Disconnect (skip the producer side if its stop timed out)
	if (wasVideoConnected && producerStop != B_TIMED_OUT)
		roster->Disconnect(videoOutput.node.node, videoOutput.source,
			videoInput.node.node, videoInput.destination);
	if (wasAudioConnected && audioProducerStop != B_TIMED_OUT)
		roster->Disconnect(audioOutput.node.node, audioOutput.source,
			audioInput.node.node, audioInput.destination);

	// Unregister AND delete consumers. UnregisterNode does not free the node;
	// deleting it stops the BMediaEventLooper control thread and releases the
	// BBufferGroup and bitmaps (see ~VideoConsumer/~AudioConsumer). Without the
	// delete, every start/stop cycle leaked a node, its control thread, the
	// 3-buffer group and up to 4 BBitmaps - unbounded for a tool built around
	// rapid start/stop cycling. The error paths already delete; this matches them.
	// Delete only once the consumer's control thread has really exited; if it is
	// stuck (frozen driver in a slow decode), leak the whole consumer rather
	// than free its buffers/bitmaps out from under the running thread (UAF).
	if (videoConsumer != NULL) {
		if (videoConsumerNode.node > 0)
			roster->UnregisterNode(videoConsumer);
		if (videoConsumer->StopAndJoin())
			delete videoConsumer;
		else
			LOG_WARNING("Leaking VideoConsumer: control thread did not exit");
	}
	if (audioConsumer != NULL) {
		if (audioConsumerNode.node > 0)
			roster->UnregisterNode(audioConsumer);
		if (audioConsumer->StopAndJoin())
			delete audioConsumer;
		else
			LOG_WARNING("Leaking AudioConsumer: control thread did not exit");
	}

	// Release the audio producer node (separately instantiated), unless its stop
	// timed out and a worker is still holding it.
	if (hadAudioProducer && audioProducerStop != B_TIMED_OUT) {
		roster->ReleaseNode(audioProducerNode);
	}
	// or our reference to someone else's node (the node itself stays)
	if (referencedAudioProducer)
		roster->ReleaseNode(audioProducerNode);

	// Release the video producer node: the one we instantiated, or our
	// reference to an existing node (which then stays, owned by the
	// media_addon_server). On a timed-out stop we leak the wedged node rather
	// than release it under a stuck StopNode; we still clear fNodeInstantiated
	// so the next StartCapture looks for a node again.
	if (nodeWasInstantiated) {
		if (producerStop != B_TIMED_OUT)
			roster->ReleaseNode(producerNode);
		if (usedLiveNode)
			LOG_DEBUG("Released our reference to node %d", (int)producerNode.node);
		fNodeInstantiated = false;
		fUsedLiveNode = false;
	}

	fTarget = NULL;

	// CRITICAL: Wait for the USB stack to fully destroy isochronous pipes.
	// The EHCI driver's usb_explore thread asynchronously cleans up endpoints
	// after we disconnect. If we immediately call StartCapture() (which triggers
	// a new alternate setting + new isochronous pipes), the old pipes may not
	// be idle yet, causing: "PANIC: USB object did not become idle!"
	// This delay gives the USB stack time to finish cleanup.
	snooze(kUSBSettleDelay);

	LOG_DEBUG("Capture stopped (with USB settle delay)");
}


// StopCaptureKeepNode removed - the system notifications during resolution
// changes are generated by Haiku's USB stack when the driver resets the
// alternate setting, not by BubiCam's Media Kit operations. The normal
// StopCapture/StartCapture flow is used with fChangingResolution flag
// in MainWindow to suppress BubiCam's own reactions to the events.


status_t
WebcamDevice::_SetupVideoConnection()
{
	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL)
		return B_ERROR;

	// Clear diagnostic logs for this connection attempt
	fDriverWarnings = "";
	fFormatNegotiationLog = "";

	status_t status;

	// Create video consumer
	fVideoConsumer = new VideoConsumer("BubiCam Video", fTarget,
		fFrameMessage);

	// Register consumer
	status = roster->RegisterNode(fVideoConsumer);
	if (status != B_OK) {
		LOG_ERROR("RegisterNode failed: %s", strerror(status));
		delete fVideoConsumer;
		fVideoConsumer = NULL;
		return status;
	}
	LOG_DEBUG("Consumer registered: node=%d", fVideoConsumer->Node().node);

	// Get video outputs from producer
	int32 outputCount = 0;
	media_output outputs[10];

	// Approach 1: Get FREE outputs for RAW_VIDEO
	status = roster->GetFreeOutputsFor(fMediaNode, outputs, 10, &outputCount,
		B_MEDIA_RAW_VIDEO);
	LOG_DEBUG("GetFreeOutputsFor: count=%d", (int)outputCount);

	// Approach 2: If no RAW_VIDEO outputs, try without type filter
	if (outputCount == 0) {
		status = roster->GetFreeOutputsFor(fMediaNode, outputs, 10, &outputCount,
			B_MEDIA_UNKNOWN_TYPE);
	}

	// Approach 3: If still no outputs, try GetAllOutputsFor
	if (outputCount == 0) {
		status = roster->GetAllOutputsFor(fMediaNode, outputs, 10, &outputCount);
	}

	if (status != B_OK || outputCount == 0) {
		_AddDriverWarning("No video outputs exposed by driver");
		return B_ERROR;
	}

	fVideoOutput = outputs[0];
	media_format& producerFormat = fVideoOutput.format;

	// ===== DRIVER DIAGNOSTIC: Analyze what the driver reports =====
	if (producerFormat.type != B_MEDIA_RAW_VIDEO) {
		_AddDriverWarning(BString().SetToFormat(
			"Driver reports unexpected format type: %d (expected B_MEDIA_RAW_VIDEO=%d)",
			producerFormat.type, B_MEDIA_RAW_VIDEO).String());
	}

	int32 driverWidth = producerFormat.u.raw_video.display.line_width;
	int32 driverHeight = producerFormat.u.raw_video.display.line_count;
	int32 driverBPR = producerFormat.u.raw_video.display.bytes_per_row;
	color_space driverColorSpace = producerFormat.u.raw_video.display.format;
	float driverFrameRate = producerFormat.u.raw_video.field_rate;

	LOG_DEBUG("Driver format: %dx%d %s bpr=%d @%.0ffps",
		(int)driverWidth, (int)driverHeight, ColorSpaceName(driverColorSpace),
		(int)driverBPR, driverFrameRate);

	// A built-in camera's add-on leaves the size of a free output as a
	// wildcard (0), meaning "any of my sizes": that is not a driver fault.
	bool sizeIsWildcard = !fIsUSBCamera
		&& (driverWidth == 0 || driverHeight == 0);
	if (sizeIsWildcard) {
		LOG_DEBUG("Output size is a wildcard; the camera picks its own size");
	}

	// Check for invalid dimensions (0x0) and fix them
	if (driverWidth == 0 || driverHeight == 0) {
		if (!sizeIsWildcard) {
			_AddDriverWarning(BString().SetToFormat(
				"Driver reports INVALID dimensions: %dx%d", (int)driverWidth,
				(int)driverHeight).String());
		}

		// FIX: Use dimensions from USB descriptors or default values
		if (fUSBVideoInfo.found && fUSBVideoInfo.formats.CountItems() > 0) {
			USBVideoFormat* usbFormat = fUSBVideoInfo.formats.ItemAt(0);
			if (usbFormat != NULL && usbFormat->frames.CountItems() > 0) {
				USBVideoFrame* frame = usbFormat->frames.ItemAt(0);
				if (frame != NULL && frame->width > 0 && frame->height > 0) {
					driverWidth = frame->width;
					driverHeight = frame->height;
					LOG_DEBUG("Using USB descriptor: %dx%d", (int)driverWidth, (int)driverHeight);
				}
			}
		}
		// If still no dimensions, use safe defaults
		if (driverWidth == 0 || driverHeight == 0) {
			driverWidth = kFallbackWidth;
			driverHeight = kFallbackHeight;
			LOG_DEBUG("Using fallback: %dx%d", (int)kFallbackWidth, (int)kFallbackHeight);
		}

		// Update the producer format with corrected dimensions
		producerFormat.u.raw_video.display.line_width = driverWidth;
		producerFormat.u.raw_video.display.line_count = driverHeight;
		if (producerFormat.u.raw_video.display.bytes_per_row == 0) {
			producerFormat.u.raw_video.display.bytes_per_row = driverWidth * 4;
		}
	}

	// Check for missing bytes_per_row
	if (driverBPR == 0 && driverWidth > 0 && !sizeIsWildcard) {
		_AddDriverWarning("Driver reports bytes_per_row=0");
	}

	// Get consumer input directly from the consumer object
	fVideoInput = fVideoConsumer->Input();
	LOG_DEBUG("Consumer input: port=%d node=%d", fVideoInput.destination.port, fVideoInput.node.node);

	if (fVideoInput.destination.port <= 0) {
		_AddDriverWarning("Consumer input has invalid port");
		return B_ERROR;
	}

	media_format format;

	// ===== APPROACH -1: Try user-requested format first =====
	// Configure the driver's resolution parameter BEFORE connecting
	if (fHasRequestedFormat && fRequestedFormat.width > 0 && fRequestedFormat.height > 0) {
		LOG_DEBUG("Trying user-requested format: %dx%d", (int)fRequestedFormat.width, (int)fRequestedFormat.height);

		// Get ParameterWeb to set the Resolution parameter
		BParameterWeb* web = NULL;
		status_t webStatus = roster->GetParameterWebFor(fMediaNode, &web);
		if (webStatus == B_OK && web != NULL) {
			for (int32 i = 0; i < web->CountParameters(); i++) {
				BParameter* param = web->ParameterAt(i);
				if (param == NULL)
					continue;

				BString paramName = param->Name();
				if (paramName.IFindFirst("Resolution") >= 0) {
					BDiscreteParameter* discrete = dynamic_cast<BDiscreteParameter*>(param);
					if (discrete != NULL) {
						// Find the index matching the requested resolution
						int32 matchIndex = -1;
						for (int32 j = 0; j < discrete->CountItems(); j++) {
							const char* itemName = discrete->ItemNameAt(j);
							if (itemName == NULL)
								continue;
							int w = 0, h = 0;
							if (sscanf(itemName, "%dx%d", &w, &h) == 2 ||
								sscanf(itemName, "%d x %d", &w, &h) == 2) {
								if (w == fRequestedFormat.width && h == fRequestedFormat.height) {
									matchIndex = j;
									break;
								}
							}
						}

						if (matchIndex >= 0) {
							int32 value = matchIndex;
							discrete->SetValue(&value, sizeof(value), -1);
						}
					}
					break;
				}
			}
			delete web;
		}
	}

	if (fHasRequestedFormat && fRequestedFormat.width > 0 && fRequestedFormat.height > 0) {

		format = media_format();
		format.type = B_MEDIA_RAW_VIDEO;
		format.u.raw_video.field_rate = fRequestedFormat.frameRate > 0 ? fRequestedFormat.frameRate : 30.0;
		format.u.raw_video.interlace = 1;
		format.u.raw_video.first_active = 0;
		format.u.raw_video.last_active = fRequestedFormat.height - 1;
		format.u.raw_video.orientation = B_VIDEO_TOP_LEFT_RIGHT;
		format.u.raw_video.pixel_width_aspect = 1;
		format.u.raw_video.pixel_height_aspect = 1;
		format.u.raw_video.display.format = B_RGB32;
		format.u.raw_video.display.line_width = fRequestedFormat.width;
		format.u.raw_video.display.line_count = fRequestedFormat.height;
		format.u.raw_video.display.bytes_per_row = fRequestedFormat.width * 4;
		format.u.raw_video.display.pixel_offset = 0;
		format.u.raw_video.display.line_offset = 0;

		status = _ConnectWithTimeout(roster, fVideoOutput.source, fVideoInput.destination,
			&format, &fVideoOutput, &fVideoInput);

		if (status == B_OK) {
			LOG_INFO("Connected: %dx%d %s @%.0ffps (user-requested)",
				(int)format.u.raw_video.display.line_width,
				(int)format.u.raw_video.display.line_count,
				ColorSpaceName(format.u.raw_video.display.format),
				format.u.raw_video.field_rate);

			fVideoConnected = true;
			fCurrentFormat.width = format.u.raw_video.display.line_width;
			fCurrentFormat.height = format.u.raw_video.display.line_count;
			fCurrentFormat.frameRate = format.u.raw_video.field_rate;
			_SetColorSpaceFromFormat(fCurrentFormat, format);
			return B_OK;
		}

		LOG_DEBUG("User format rejected: %s", strerror(status));
	}

	// ===== APPROACH 0: Use CodyCam-style FULLY SPECIFIED format =====
	// Not for a camera that is not on USB: 320x240 is what a USB webcam
	// can always send, but the FaceTime HD camera accepts it too and would
	// then run at a quarter of its size. Such a camera picks its own size
	// (its preferences' choice) from the wildcard format of APPROACH 1.
	if (fIsUSBCamera) {
		LOG_DEBUG("Trying CodyCam-style 320x240 RGB32...");

		// Create a FULLY SPECIFIED format like CodyCam does
		// {field_rate, interlace, first_active, last_active, orientation,
		//  pixel_width_aspect, pixel_height_aspect, display{format, line_width, line_count, bytes_per_row, ...}}
		format = media_format();
		format.type = B_MEDIA_RAW_VIDEO;
		media_raw_video_format vid_format = {
			30.0,                    // field_rate (fps)
			1,                       // interlace
			0,                       // first_active
			239,                     // last_active (height - 1)
			B_VIDEO_TOP_LEFT_RIGHT,  // orientation
			1,                       // pixel_width_aspect
			1,                       // pixel_height_aspect
			{                        // display
				B_RGB32,             // format (colorspace)
				320,                 // line_width
				240,                 // line_count
				320 * 4,             // bytes_per_row (4 bytes per pixel for RGB32)
				0,                   // pixel_offset
				0                    // line_offset
			}
		};
		format.u.raw_video = vid_format;

		status = _ConnectWithTimeout(roster, fVideoOutput.source, fVideoInput.destination,
			&format, &fVideoOutput, &fVideoInput);

		if (status == B_OK) {
			LOG_INFO("Connected: %dx%d %s @%.0ffps (CodyCam-style)",
				(int)format.u.raw_video.display.line_width,
				(int)format.u.raw_video.display.line_count,
				ColorSpaceName(format.u.raw_video.display.format),
				format.u.raw_video.field_rate);

			fVideoConnected = true;

			if (format.type == B_MEDIA_RAW_VIDEO) {
				fCurrentFormat.width = format.u.raw_video.display.line_width;
				fCurrentFormat.height = format.u.raw_video.display.line_count;
				fCurrentFormat.frameRate = format.u.raw_video.field_rate;
			}
			_SetColorSpaceFromFormat(fCurrentFormat, format);

			return B_OK;
		}

		LOG_DEBUG("CodyCam-style rejected: %s", strerror(status));
	}

	// ===== APPROACH 1: Pure wildcard format =====
	LOG_DEBUG("Trying wildcard format...");
	format = media_format();
	format.type = B_MEDIA_RAW_VIDEO;
	format.u.raw_video = media_raw_video_format::wildcard;

	status = _ConnectWithTimeout(roster, fVideoOutput.source, fVideoInput.destination,
		&format, &fVideoOutput, &fVideoInput);

	if (status == B_OK) {
		LOG_INFO("Connected: %dx%d %s @%.0ffps (wildcard)",
			(int)format.u.raw_video.display.line_width,
			(int)format.u.raw_video.display.line_count,
			ColorSpaceName(format.u.raw_video.display.format),
			format.u.raw_video.field_rate);

		fVideoConnected = true;

		if (format.type == B_MEDIA_RAW_VIDEO) {
			fCurrentFormat.width = format.u.raw_video.display.line_width;
			fCurrentFormat.height = format.u.raw_video.display.line_count;
			fCurrentFormat.frameRate = format.u.raw_video.field_rate;
		}
		_SetColorSpaceFromFormat(fCurrentFormat, format);

		return B_OK;
	}

	LOG_DEBUG("Wildcard rejected: %s", strerror(status));

	// ===== APPROACH 2: Try ENCODED_VIDEO (MJPEG) format =====
	LOG_DEBUG("Trying encoded video (MJPEG)...");
	format = media_format();
	format.type = B_MEDIA_ENCODED_VIDEO;
	format.u.encoded_video = media_encoded_video_format::wildcard;

	status = _ConnectWithTimeout(roster, fVideoOutput.source, fVideoInput.destination,
		&format, &fVideoOutput, &fVideoInput);

	if (status == B_OK) {
		LOG_INFO("Connected: encoded video type=%d", format.type);
		fVideoConnected = true;
		_SetColorSpaceFromFormat(fCurrentFormat, format);
		return B_OK;
	}

	LOG_DEBUG("Encoded video rejected: %s", strerror(status));

	// ===== APPROACH 3: B_MEDIA_UNKNOWN_TYPE - fully permissive =====
	LOG_DEBUG("Trying unknown type (permissive)...");
	format = media_format();
	format.type = B_MEDIA_UNKNOWN_TYPE;

	status = _ConnectWithTimeout(roster, fVideoOutput.source, fVideoInput.destination,
		&format, &fVideoOutput, &fVideoInput);

	if (status == B_OK) {
		LOG_INFO("Connected: unknown type, negotiated=%d", format.type);
		fVideoConnected = true;
		_SetColorSpaceFromFormat(fCurrentFormat, format);
		return B_OK;
	}

	LOG_DEBUG("Unknown type rejected: %s", strerror(status));

	// ===== BUILD LIST OF RESOLUTIONS TO TRY =====

	// Structure to hold resolution attempts
	struct ResolutionAttempt {
		int32 width;
		int32 height;
		color_space colorSpace;
		const char* source;
	};

	// BObjectList with owning=true (second template param) auto-deletes items
	BObjectList<ResolutionAttempt, true> attempts(20);

	// Priority 1: Use resolutions from USB descriptor parsing (if available)
	if (fUSBVideoInfo.found && fUSBVideoInfo.formats.CountItems() > 0) {
		LOG_DEBUG("Trying USB descriptor resolutions...");
		for (int32 f = 0; f < fUSBVideoInfo.formats.CountItems(); f++) {
			USBVideoFormat* usbFormat = fUSBVideoInfo.formats.ItemAt(f);
			if (usbFormat == NULL) continue;

			for (int32 fr = 0; fr < usbFormat->frames.CountItems(); fr++) {
				USBVideoFrame* frame = usbFormat->frames.ItemAt(fr);
				if (frame == NULL || frame->width == 0 || frame->height == 0) continue;

				ResolutionAttempt* attempt = new ResolutionAttempt();
				attempt->width = frame->width;
				attempt->height = frame->height;
				attempt->colorSpace = B_YCbCr422;  // UVC typically uses YUY2
				attempt->source = "USB";
				attempts.AddItem(attempt);
			}
		}
	} else {
		_AddDriverWarning("No USB descriptor info, using fallbacks");
	}

	// Priority 2: Use driver-declared resolution (if valid)
	if (driverWidth > 0 && driverHeight > 0) {
		ResolutionAttempt* attempt = new ResolutionAttempt();
		attempt->width = driverWidth;
		attempt->height = driverHeight;
		attempt->colorSpace = driverColorSpace != 0 ? driverColorSpace : B_YCbCr422;
		attempt->source = "driver";
		attempts.AddItem(attempt);
	}

	// Priority 3: Common fallback resolutions (320x240 first like CodyCam)
	static const struct { int32 w; int32 h; } fallbackRes[] = {
		{320, 240}, {640, 480}, {800, 600}, {1280, 720}, {352, 288}, {176, 144}
	};
	for (size_t i = 0; i < sizeof(fallbackRes)/sizeof(fallbackRes[0]); i++) {
		ResolutionAttempt* attempt = new ResolutionAttempt();
		attempt->width = fallbackRes[i].w;
		attempt->height = fallbackRes[i].h;
		attempt->colorSpace = B_YCbCr422;
		attempt->source = "fallback";
		attempts.AddItem(attempt);
	}

	// ===== TRY EACH RESOLUTION =====
	status = B_ERROR;
	int32 attemptNum = 0;

	for (int32 i = 0; i < attempts.CountItems() && status != B_OK; i++) {
		ResolutionAttempt* attempt = attempts.ItemAt(i);

		// Skip duplicates
		bool isDuplicate = false;
		for (int32 j = 0; j < i; j++) {
			ResolutionAttempt* prev = attempts.ItemAt(j);
			if (prev->width == attempt->width && prev->height == attempt->height &&
				prev->colorSpace == attempt->colorSpace) {
				isDuplicate = true;
				break;
			}
		}
		if (isDuplicate) continue;

		attemptNum++;
		LOG_DEBUG("Trying %dx%d %s (%s)...",
			attempt->width, attempt->height,
			ColorSpaceName(attempt->colorSpace), attempt->source);

		// Build format structure like CodyCam does
		format = media_format();
		format.type = B_MEDIA_RAW_VIDEO;
		// field_rate = 0 means let producer decide (like CodyCam)
		format.u.raw_video.field_rate = 0;
		format.u.raw_video.interlace = 1;
		format.u.raw_video.first_active = 0;
		format.u.raw_video.last_active = attempt->height - 1;
		format.u.raw_video.orientation = B_VIDEO_TOP_LEFT_RIGHT;
		format.u.raw_video.pixel_width_aspect = 1;
		format.u.raw_video.pixel_height_aspect = 1;
		format.u.raw_video.display.format = attempt->colorSpace;
		format.u.raw_video.display.line_width = attempt->width;
		format.u.raw_video.display.line_count = attempt->height;
		format.u.raw_video.display.bytes_per_row = attempt->width *
			(attempt->colorSpace == B_RGB32 ? 4 : 2);
		format.u.raw_video.display.pixel_offset = 0;
		format.u.raw_video.display.line_offset = 0;

		status = _ConnectWithTimeout(roster, fVideoOutput.source, fVideoInput.destination,
			&format, &fVideoOutput, &fVideoInput);

		if (status != B_OK) {
			// If YCbCr422 failed, try RGB32 at same resolution
			if (attempt->colorSpace == B_YCbCr422) {
				attemptNum++;
				format.u.raw_video.display.format = B_RGB32;
				format.u.raw_video.display.bytes_per_row = attempt->width * 4;

				status = _ConnectWithTimeout(roster, fVideoOutput.source, fVideoInput.destination,
					&format, &fVideoOutput, &fVideoInput);
			}
		}
	}

	// Last resort: wildcard format
	if (status != B_OK) {
		attemptNum++;
		LOG_DEBUG("Last resort: wildcard...");

		format.type = B_MEDIA_RAW_VIDEO;
		format.u.raw_video = media_raw_video_format::wildcard;

		status = _ConnectWithTimeout(roster, fVideoOutput.source, fVideoInput.destination,
			&format, &fVideoOutput, &fVideoInput);
	}

	// ===== RESULT =====
	if (status != B_OK) {
		_AddDriverWarning(BString().SetToFormat(
			"Format negotiation failed after %d attempts", attemptNum).String());
		LOG_ERROR("Connection failed: %s", strerror(status));
		return status;
	}

	// Success!
	LOG_INFO("Connected: %dx%d %s @%.0ffps (attempt %d)",
		(int)format.u.raw_video.display.line_width,
		(int)format.u.raw_video.display.line_count,
		ColorSpaceName(format.u.raw_video.display.format),
		format.u.raw_video.field_rate, attemptNum);

	fVideoConnected = true;

	// Update format info
	if (format.type == B_MEDIA_RAW_VIDEO) {
		fCurrentFormat.width = format.u.raw_video.display.line_width;
		fCurrentFormat.height = format.u.raw_video.display.line_count;
		fCurrentFormat.frameRate = format.u.raw_video.field_rate;
	}
	_SetColorSpaceFromFormat(fCurrentFormat, format);

	return B_OK;
}


void
WebcamDevice::UpdateActualResolution(int32 width, int32 height)
{
	if (width > 0 && height > 0
		&& (fCurrentFormat.width != width || fCurrentFormat.height != height)) {
		fprintf(stderr, "WebcamDevice: Actual frame resolution %dx%d "
			"differs from negotiated %dx%d, updating\n",
			(int)width, (int)height,
			(int)fCurrentFormat.width, (int)fCurrentFormat.height);
		fCurrentFormat.width = width;
		fCurrentFormat.height = height;
	}
}


/*static*/ float
WebcamDevice::RequiredMicroframeBytes(int32 width, int32 height,
	float fps, bool isMjpeg)
{
	if (width <= 0 || height <= 0 || fps <= 0.0f)
		return 0.0f;
	// Uncompressed YUY2-class payloads: 2 bytes/pixel. MJPEG typically
	// compresses ~8x (same conservative ratio the UVC driver uses).
	float frameBytes = (float)width * (float)height * 2.0f;
	if (isMjpeg)
		frameBytes /= 8.0f;
	// USB 2.0 high-speed: 8000 microframes/second.
	return frameBytes * fps / 8000.0f;
}


/*static*/ bool
WebcamDevice::FormatNeedsHighBandwidth(const VideoFormat& format)
{
	float fps = format.frameRate > 0.0f ? format.frameRate : 30.0f;
	bool isMjpeg = strcasecmp(format.colorSpace, "MJPEG") == 0;
	return RequiredMicroframeBytes(format.width, format.height,
		fps, isMjpeg) > (float)kMaxSingleTransactionBytes;
}


const VideoFormat*
WebcamDevice::BestFittingFormat() const
{
	const VideoFormat* best = NULL;
	int64 bestArea = -1;
	const VideoFormat* smallest = NULL;
	int64 smallestArea = INT64_MAX;
	for (int32 i = 0; i < fSupportedFormats.CountItems(); i++) {
		const VideoFormat* format = fSupportedFormats.ItemAt(i);
		if (format == NULL || format->width <= 0 || format->height <= 0)
			continue;
		int64 area = (int64)format->width * (int64)format->height;
		if (area < smallestArea) {
			smallestArea = area;
			smallest = format;
		}
		if (!FormatNeedsHighBandwidth(*format) && area > bestArea) {
			bestArea = area;
			best = format;
		}
	}
	// No format fits a single-transaction endpoint: fall back to the
	// smallest overall (least bandwidth) rather than nothing.
	return best != NULL ? best : smallest;
}


status_t
WebcamDevice::_SetupAudioConnection()
{
	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL)
		return B_ERROR;

	status_t status;

	// Create audio consumer
	fAudioConsumer = new AudioConsumer("BubiCam Audio", fTarget,
		fAudioLevelMessage);

	// Register consumer
	status = roster->RegisterNode(fAudioConsumer);
	if (status != B_OK) {
		LOG_DEBUG("Failed to register audio consumer: %s", strerror(status));
		delete fAudioConsumer;
		fAudioConsumer = NULL;
		return status;
	}

	// Strategy 1: Try to get audio outputs directly from the video producer node.
	int32 outputCount = 0;
	media_output outputs[10];
	status = roster->GetFreeOutputsFor(fMediaNode, outputs, 10, &outputCount,
		B_MEDIA_RAW_AUDIO);

	LOG_INFO("Audio: video node has %d audio outputs (status=%s)",
		(int)outputCount, strerror(status));

	if (status != B_OK || outputCount == 0) {
		LOG_INFO("No audio output on video node, searching for webcam AudioProducer...");

		media_node audioNode;
		bool foundAudioNode = false;

		// If user selected a specific live node, use that
		if (fAudioNodeID > 0) {
			status = roster->GetNodeFor(fAudioNodeID, &audioNode);
			if (status == B_OK) {
				status = roster->GetFreeOutputsFor(audioNode, outputs, 10,
					&outputCount, B_MEDIA_RAW_AUDIO);
				if (status == B_OK && outputCount > 0) {
					foundAudioNode = true;
					fAudioProducerNode = audioNode;
					// Not instantiated by us - it's a live node reference
					fAudioProducerInstantiated = false;
					fAudioProducerReferenced = true;
					LOG_INFO("Using user-selected audio node ID=%d", fAudioNodeID);
				} else {
					roster->ReleaseNode(audioNode);
				}
			}
		}

		// Strategy 2: Search dormant nodes for an AudioProducer from the same
		// addon as our video node. The UVC driver registers video and audio
		// as separate flavors under the same media_addon.
		if (!foundAudioNode) {
			const int32 kMaxNodes = 64;
			dormant_node_info dormantNodes[kMaxNodes];
			int32 dormantCount = kMaxNodes;

			status = roster->GetDormantNodes(dormantNodes, &dormantCount,
				NULL, NULL, NULL, B_BUFFER_PRODUCER, 0);

			LOG_INFO("Audio: scanning %d dormant nodes for webcam audio (our addon=%d)",
				(int)dormantCount, (int)fDormantInfo.addon);

			for (int32 i = 0; i < dormantCount && !foundAudioNode; i++) {
				// Match by addon ID - same driver, different flavor
				if (dormantNodes[i].addon != fDormantInfo.addon)
					continue;
				// Skip our own video flavor
				if (dormantNodes[i].flavor_id == fDormantInfo.flavor_id)
					continue;

				// Check if this flavor produces raw audio
				dormant_flavor_info flavorInfo;
				status = roster->GetDormantFlavorInfoFor(dormantNodes[i], &flavorInfo);
				if (status != B_OK)
					continue;

				bool hasAudioOutput = false;
				for (int32 j = 0; j < flavorInfo.out_format_count; j++) {
					if (flavorInfo.out_formats[j].type == B_MEDIA_RAW_AUDIO) {
						hasAudioOutput = true;
						break;
					}
				}

				if (!hasAudioOutput)
					continue;

				LOG_INFO("Audio: found webcam AudioProducer '%s' (addon=%d flavor=%d)",
					dormantNodes[i].name,
					(int)dormantNodes[i].addon,
					(int)dormantNodes[i].flavor_id);

				// Instantiate the audio node
				// Try without flags first (faster, avoids 15s timeout on
				// B_FLAVOR_IS_GLOBAL with some drivers)
				status = roster->InstantiateDormantNode(dormantNodes[i],
					&audioNode, 0);
				if (status != B_OK) {
					LOG_INFO("Audio: local instantiate failed (%s), trying global",
						strerror(status));
					status = roster->InstantiateDormantNode(dormantNodes[i],
						&audioNode, B_FLAVOR_IS_GLOBAL);
				}

				if (status == B_OK) {
					status = roster->GetFreeOutputsFor(audioNode, outputs, 10,
						&outputCount, B_MEDIA_RAW_AUDIO);
					if (status == B_OK && outputCount > 0) {
						foundAudioNode = true;
						fAudioProducerNode = audioNode;
						fAudioProducerInstantiated = true;
						LOG_INFO("Audio: webcam AudioProducer instantiated, %d outputs",
							(int)outputCount);
					} else {
						LOG_INFO("Audio: AudioProducer has no free outputs");
						roster->ReleaseNode(audioNode);
					}
				} else {
					LOG_INFO("Audio: failed to instantiate AudioProducer: %s",
						strerror(status));
				}
			}
		}

		// Strategy 3: the camera's microphone as the system's USB audio
		// driver publishes it. A UVC camera's microphone is a USB Audio Class
		// interface: usb_audio drives it and names its node after the USB
		// product string (with " #2"... for identical devices), and a webcam
		// driver that leaves it to usb_audio has no audio flavor of its own.
		if (!foundAudioNode && fUSBInfo.productName.Length() > 0) {
			const int32 kMaxLiveNodes = 32;
			live_node_info liveNodes[kMaxLiveNodes];
			int32 liveCount = kMaxLiveNodes;
			media_format audioFormat;
			audioFormat.type = B_MEDIA_RAW_AUDIO;
			audioFormat.u.raw_audio = media_raw_audio_format::wildcard;
			status = roster->GetLiveNodes(liveNodes, &liveCount, NULL,
				&audioFormat, NULL, B_BUFFER_PRODUCER | B_PHYSICAL_INPUT);
			const char* product = fUSBInfo.productName.String();
			size_t productLength = strlen(product);
			for (int32 i = 0; status == B_OK && i < liveCount
					&& !foundAudioNode; i++) {
				if (liveNodes[i].node.node == fMediaNode.node)
					continue;
				const char* name = liveNodes[i].name;
				if (strncmp(name, product, productLength) != 0
					|| (name[productLength] != '\0'
						&& strncmp(name + productLength, " #", 2) != 0)) {
					continue;
				}
				if (roster->GetFreeOutputsFor(liveNodes[i].node, outputs, 10,
						&outputCount, B_MEDIA_RAW_AUDIO) != B_OK
					|| outputCount == 0) {
					LOG_INFO("Audio: USB audio node '%s' has no free outputs",
						name);
					continue;
				}
				foundAudioNode = true;
				fAudioProducerNode = liveNodes[i].node;
				fAudioProducerInstantiated = false;
				// A sound card's input only produces while it runs, and
				// nothing else starts the input of a camera.
				fAudioProducerStarted = true;
				LOG_INFO("Audio: using the camera's USB audio node '%s' (%d)",
					name, (int)liveNodes[i].node.node);
			}
		}

		// NOTE: "Auto" deliberately does NOT fall back to the system default
		// audio input (roster->GetAudioInput()). Connecting the system input -
		// e.g. HD Audio through Haiku's MultiAudioNode - divides by
		// bytesPerSample * channel_count in the driver's Connect(); with a
		// wildcard channel_count that is a divide-by-zero that crashes the whole
		// media_addon_server, and specializing the negotiated format does not
		// stop it (the driver uses its own internal format). So "Auto" uses only
		// the webcam's own audio (Strategies 1-2). To capture the system
		// microphone, pick that input explicitly from the Audio menu, which
		// warns about the driver-crash risk first.

		// Strategy 4: a camera that is not on USB, such as a laptop's
		// built-in camera, has no microphone of its own: the one next to it
		// is the computer's, the system's audio input. It is the input of a
		// sound card that already runs for playback, so it is neither
		// started nor stopped here.
		if (!foundAudioNode && fAudioNodeID < 0 && !fIsUSBCamera) {
			if (roster->GetAudioInput(&audioNode) == B_OK) {
				live_node_info liveInfo;
				const char* inputName = "?";
				if (roster->GetLiveNodeInfo(audioNode, &liveInfo) == B_OK)
					inputName = liveInfo.name;
				if (roster->GetFreeOutputsFor(audioNode, outputs, 10,
						&outputCount, B_MEDIA_RAW_AUDIO) == B_OK
					&& outputCount > 0) {
					foundAudioNode = true;
					fAudioProducerNode = audioNode;
					fAudioProducerInstantiated = false;
					fAudioProducerReferenced = true;
					LOG_INFO("Audio: using the system audio input '%s' (%d) "
						"for the built-in camera", inputName,
						(int)audioNode.node);
				} else {
					LOG_INFO("Audio: the system audio input '%s' has no free "
						"outputs", inputName);
					roster->ReleaseNode(audioNode);
				}
			} else
				LOG_INFO("Audio: no system audio input");
		}

		if (!foundAudioNode) {
			LOG_INFO("No audio input available - VU meter disabled");
			roster->UnregisterNode(fAudioConsumer);
			delete fAudioConsumer;
			fAudioConsumer = NULL;
			return B_ERROR;
		}
	}

	fAudioOutput = outputs[0];

	// Get consumer input
	int32 inputCount = 0;
	media_input inputs[1];
	status = roster->GetFreeInputsFor(fAudioConsumer->Node(), inputs, 1,
		&inputCount, B_MEDIA_RAW_AUDIO);

	if (status != B_OK || inputCount == 0) {
		roster->UnregisterNode(fAudioConsumer);
		delete fAudioConsumer;
		fAudioConsumer = NULL;
		return B_ERROR;
	}

	fAudioInput = inputs[0];

	// Connect producer to consumer.
	// Use the producer's advertised format rather than wildcard to avoid
	// divide-by-zero crashes in buggy drivers (e.g., AudioProducer::Connect
	// divides by channel_count * sample_size, which are 0 in wildcard format).
	media_format format = fAudioOutput.format;
	if (format.type != B_MEDIA_RAW_AUDIO) {
		format.type = B_MEDIA_RAW_AUDIO;
		format.u.raw_audio = media_raw_audio_format::wildcard;
	}
	// Ensure critical fields are non-zero to prevent driver crashes
	if (format.u.raw_audio.channel_count == 0)
		format.u.raw_audio.channel_count = 2;
	if (format.u.raw_audio.frame_rate == 0)
		format.u.raw_audio.frame_rate = 48000.0f;
	if (format.u.raw_audio.format == 0)
		format.u.raw_audio.format = media_raw_audio_format::B_AUDIO_SHORT;

	status = _ConnectWithTimeout(roster, fAudioOutput.source, fAudioInput.destination,
		&format, &fAudioOutput, &fAudioInput);

	if (status != B_OK) {
		LOG_DEBUG("Failed to connect audio: %s", strerror(status));
		if (status == B_TIMED_OUT) {
			// A wedged Connect worker may still call our consumer's Connected()
			// later; leak the consumer instead of deleting it under that worker.
			fAudioConsumer = NULL;
		} else {
			roster->UnregisterNode(fAudioConsumer);
			delete fAudioConsumer;
			fAudioConsumer = NULL;
		}
		return status;
	}

	fAudioConnected = true;

	// Update audio info from the actual connected output format.
	// roster->Connect() updates fAudioOutput with the real negotiated format,
	// while the 'format' in/out parameter may still contain wildcards.
	media_format actualFormat = fAudioOutput.format;
	if (actualFormat.type == B_MEDIA_RAW_AUDIO) {
		fAudioSampleRate = actualFormat.u.raw_audio.frame_rate;
		fAudioChannels = actualFormat.u.raw_audio.channel_count;

		switch (actualFormat.u.raw_audio.format) {
			case media_raw_audio_format::B_AUDIO_UCHAR:
				fAudioBitsPerSample = 8;
				break;
			case media_raw_audio_format::B_AUDIO_SHORT:
				fAudioBitsPerSample = 16;
				break;
			case media_raw_audio_format::B_AUDIO_INT:
			case media_raw_audio_format::B_AUDIO_FLOAT:
				fAudioBitsPerSample = 32;
				break;
			default:
				fAudioBitsPerSample = 16;
				break;
		}
	}

	// Fallback: if output format was wildcard, use the input format
	if (fAudioSampleRate <= 0 || fAudioChannels <= 0) {
		actualFormat = fAudioInput.format;
		if (actualFormat.type == B_MEDIA_RAW_AUDIO) {
			if (fAudioSampleRate <= 0)
				fAudioSampleRate = actualFormat.u.raw_audio.frame_rate;
			if (fAudioChannels <= 0)
				fAudioChannels = actualFormat.u.raw_audio.channel_count;
		}
	}

	// Last resort: use sane defaults matching common webcam audio
	if (fAudioSampleRate <= 0)
		fAudioSampleRate = 32000.0f;
	if (fAudioChannels <= 0)
		fAudioChannels = 2;
	if (fAudioBitsPerSample <= 0)
		fAudioBitsPerSample = 16;

	LOG_INFO("Audio params for recording: %.0f Hz, %d ch, %d bit",
		fAudioSampleRate, (int)fAudioChannels, (int)fAudioBitsPerSample);

	return B_OK;
}


void
WebcamDevice::_TeardownConnections()
{
	// This function is now only called from destructor as a safety net
	// StopCapture() handles all the cleanup directly
	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL)
		return;

	// Just ensure everything is cleared - StopCapture should have done this already
	if (fVideoConnected) {
		roster->Disconnect(fVideoOutput.node.node, fVideoOutput.source,
			fVideoInput.node.node, fVideoInput.destination);
		fVideoConnected = false;
	}

	if (fAudioConnected) {
		roster->Disconnect(fAudioOutput.node.node, fAudioOutput.source,
			fAudioInput.node.node, fAudioInput.destination);
		fAudioConnected = false;
	}

	// Clear consumer pointers (they should already be NULL from StopCapture)
	fVideoConsumer = NULL;
	fAudioConsumer = NULL;

	// Release the producer node: for an existing node this returns only the
	// reference GetNodeFor() took, and the node itself stays
	if (fNodeInstantiated) {
		roster->ReleaseNode(fMediaNode);
		fNodeInstantiated = false;
		fUsedLiveNode = false;

		// Allow USB stack to settle after releasing the node
		snooze(kUSBSettleDelay);
	}
}


void
WebcamDevice::_AddDriverWarning(const char* warning)
{
	if (fDriverWarnings.Length() > 0)
		fDriverWarnings << "\n";
	fDriverWarnings << "⚠ " << warning;
	LOG_WARNING("%s", warning);
}


void
WebcamDevice::_LogFormatNegotiation(const char* message)
{
	if (fFormatNegotiationLog.Length() > 0)
		fFormatNegotiationLog << "\n";
	fFormatNegotiationLog << message;
	LOG_DEBUG("%s", message);
}
