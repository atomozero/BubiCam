/*
 * BubiCam - Webcam Driver Tester for Haiku OS
 * Copyright (c) 2024 BubiCam Contributors
 * MIT License
 */

#include "AudioConsumer.h"

#include <Autolock.h>
#include <Buffer.h>
#include <TimeSource.h>

#include <stdio.h>
#include <string.h>
#include <math.h>

// Logging macros using centralized ErrorUtils
#define LOG_MODULE "AudioConsumer"
#include "ErrorUtils.h"


const bigtime_t kAudioLatency = 10000;  // 10ms
const bigtime_t kLevelUpdateInterval = 50000;  // 50ms between VU updates


AudioConsumer::AudioConsumer(const char* name, BLooper* target,
	uint32 levelMessage)
	:
	BMediaNode(name),
	BMediaEventLooper(),
	BBufferConsumer(B_MEDIA_RAW_AUDIO),
	fTarget(target),
	fLevelMessage(levelMessage),
	fConnected(false),
	fInternalLatency(kAudioLatency),
	fLastLevelTime(0),
	fSmoothedLeft(0.0f),
	fSmoothedRight(0.0f),
	fBufferCount(0),
	fLevelLogCount(0),
	fSink(NULL),
	fSwapScratch(NULL),
	fSwapScratchSize(0),
	fJoined(false)
{
	fInput = media_input();
	fFormat = media_format();
}


bool
AudioConsumer::StopAndJoin(bigtime_t timeout)
{
	if (fJoined)
		return true;
	fJoined = true;

	thread_id looperThread = ControlThread();
	Quit();
	if (looperThread < 0)
		return true;

	bigtime_t deadline = system_time() + timeout;
	while (system_time() < deadline) {
		thread_info info;
		if (get_thread_info(looperThread, &info) != B_OK) {
			status_t exitValue;
			wait_for_thread(looperThread, &exitValue);
			return true;
		}
		snooze(50000);  // 50ms
	}
	return false;  // control thread still running
}


AudioConsumer::~AudioConsumer()
{
	// The control thread must be gone before we free the swap scratch it uses.
	// StopCapture calls StopAndJoin() first and only deletes us on success, so
	// reaching here normally means the thread exited.
	if (!StopAndJoin())
		fprintf(stderr, "~AudioConsumer: control thread still live at delete\n");

	delete[] fSwapScratch;
}


BMediaAddOn*
AudioConsumer::AddOn(int32* internalId) const
{
	if (internalId != NULL)
		*internalId = 0;
	return NULL;
}


void
AudioConsumer::NodeRegistered()
{
	fInput.destination.port = ControlPort();
	fInput.destination.id = 0;
	fInput.node = Node();
	strlcpy(fInput.name, "Audio Input", sizeof(fInput.name));

	fInput.format.type = B_MEDIA_RAW_AUDIO;
	fInput.format.u.raw_audio = media_raw_audio_format::wildcard;

	SetPriority(B_REAL_TIME_PRIORITY);
	Run();
}


status_t
AudioConsumer::RequestCompleted(const media_request_info& info)
{
	return B_OK;
}


void
AudioConsumer::HandleEvent(const media_timed_event* event,
	bigtime_t lateness, bool realTimeEvent)
{
	switch (event->type) {
		case BTimedEventQueue::B_START:
			break;

		case BTimedEventQueue::B_STOP:
			EventQueue()->FlushEvents(0, BTimedEventQueue::B_ALWAYS, true,
				BTimedEventQueue::B_HANDLE_BUFFER);
			break;

		case BTimedEventQueue::B_HANDLE_BUFFER:
		{
			BBuffer* buffer = const_cast<BBuffer*>(
				static_cast<const BBuffer*>(event->pointer));
			if (buffer != NULL) {
				if (RunState() == BMediaEventLooper::B_STARTED) {
					_HandleBuffer(buffer);
				}
				buffer->Recycle();
			}
			break;
		}

		default:
			break;
	}
}


status_t
AudioConsumer::AcceptFormat(const media_destination& dest,
	media_format* format)
{
	if (dest != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;

	if (format->type != B_MEDIA_RAW_AUDIO)
		return B_MEDIA_BAD_FORMAT;

	// Specialize wildcard fields before the producer finalizes the connection.
	// Some audio drivers (e.g. Haiku's MultiAudioNode / HD Audio) compute their
	// frame size as bytesPerSample * channel_count and DIVIDE by it in
	// Connect(); a wildcard (0) channel_count or sample format then triggers a
	// divide-by-zero that crashes media_addon_server. The producer's
	// FormatProposal can re-wildcard what _SetupAudioConnection filled in, so
	// pin sane values here - the last point before the producer's Connect().
	media_raw_audio_format& raw = format->u.raw_audio;
	if (raw.channel_count == 0)
		raw.channel_count = 2;
	if (raw.frame_rate == 0)
		raw.frame_rate = 48000.0f;
	if (raw.format == 0)
		raw.format = media_raw_audio_format::B_AUDIO_SHORT;

	return B_OK;
}


status_t
AudioConsumer::GetNextInput(int32* cookie, media_input* outInput)
{
	if (*cookie != 0)
		return B_BAD_INDEX;

	*outInput = fInput;
	(*cookie)++;

	return B_OK;
}


void
AudioConsumer::DisposeInputCookie(int32 cookie)
{
}


void
AudioConsumer::BufferReceived(BBuffer* buffer)
{
	if (buffer == NULL)
		return;

	if (RunState() != BMediaEventLooper::B_STARTED) {
		buffer->Recycle();
		return;
	}

	media_timed_event event(buffer->Header()->start_time,
		BTimedEventQueue::B_HANDLE_BUFFER, buffer,
		BTimedEventQueue::B_RECYCLE_BUFFER);

	if (EventQueue()->AddEvent(event) != B_OK)
		buffer->Recycle();
}


void
AudioConsumer::ProducerDataStatus(const media_destination& forWhom,
	int32 status, bigtime_t atPerformanceTime)
{
}


status_t
AudioConsumer::GetLatencyFor(const media_destination& forWhom,
	bigtime_t* outLatency, media_node_id* outTimesource)
{
	if (forWhom != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;

	*outLatency = fInternalLatency;
	*outTimesource = TimeSource()->ID();

	return B_OK;
}


status_t
AudioConsumer::Connected(const media_source& producer,
	const media_destination& where, const media_format& withFormat,
	media_input* outInput)
{
	if (where != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;

	fInput.source = producer;
	// The input returned here carries the connection's format: the Media
	// Kit passes it on to the producer's Connect(). Returned with the
	// wildcard it started with, MultiAudioNode::Connect() divided by its
	// zero channel count and sample size and took media_addon_server down.
	fInput.format = withFormat;
	fFormat = withFormat;
	fConnected = true;

	*outInput = fInput;

	// Log the negotiated audio format
	if (withFormat.type == B_MEDIA_RAW_AUDIO) {
		const char* fmtName = "unknown";
		switch (withFormat.u.raw_audio.format) {
			case media_raw_audio_format::B_AUDIO_UCHAR: fmtName = "uint8"; break;
			case media_raw_audio_format::B_AUDIO_SHORT: fmtName = "int16"; break;
			case media_raw_audio_format::B_AUDIO_INT:   fmtName = "int32"; break;
			case media_raw_audio_format::B_AUDIO_FLOAT: fmtName = "float"; break;
		}
		LOG_INFO("Audio connected: %g Hz, %d ch, %s, byte_order=%d, buf=%zu",
			withFormat.u.raw_audio.frame_rate,
			(int)withFormat.u.raw_audio.channel_count,
			fmtName,
			(int)withFormat.u.raw_audio.byte_order,
			(size_t)withFormat.u.raw_audio.buffer_size);
	}

	return B_OK;
}


void
AudioConsumer::Disconnected(const media_source& producer,
	const media_destination& where)
{
	if (where != fInput.destination || producer != fInput.source)
		return;

	fConnected = false;
	fInput.source = media_source::null;
	fInput.format.u.raw_audio = media_raw_audio_format::wildcard;
}


status_t
AudioConsumer::FormatChanged(const media_source& producer,
	const media_destination& consumer, int32 changeTag,
	const media_format& format)
{
	if (consumer != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;

	fInput.format = format;
	fFormat = format;
	return B_OK;
}


void
AudioConsumer::SetTarget(BLooper* target)
{
	BAutolock lock(fTargetLock);
	fTarget = target;
}


void
AudioConsumer::SetAudioSink(AudioSink* sink)
{
	BAutolock lock(fSinkLock);
	fSink = sink;
}


void
AudioConsumer::ClearAudioSink()
{
	BAutolock lock(fSinkLock);
	fSink = NULL;
}


void
AudioConsumer::_HandleBuffer(BBuffer* buffer)
{
	if (buffer == NULL)
		return;

	// Log first buffer details for debugging
	if (++fBufferCount <= 2) {
		size_t bufSize = buffer->SizeUsed();
		int32 ch = fFormat.u.raw_audio.channel_count;
		uint32 fmt = fFormat.u.raw_audio.format;
		int32 sampleSize = 2;
		switch (fmt) {
			case media_raw_audio_format::B_AUDIO_UCHAR: sampleSize = 1; break;
			case media_raw_audio_format::B_AUDIO_SHORT: sampleSize = 2; break;
			case media_raw_audio_format::B_AUDIO_INT:   sampleSize = 4; break;
			case media_raw_audio_format::B_AUDIO_FLOAT: sampleSize = 4; break;
		}
		int32 expectedFrameSize = ch * sampleSize;
		LOG_INFO("Audio buffer #%d: %zu bytes, %d ch x %d bytes = %d per frame, "
			"frames=%zu, byte_order=%d",
			(int)fBufferCount, bufSize, (int)ch, (int)sampleSize,
			(int)expectedFrameSize,
			expectedFrameSize > 0 ? bufSize / expectedFrameSize : 0,
			(int)fFormat.u.raw_audio.byte_order);

		// Dump first 16 bytes to see raw data
		if (bufSize >= 16) {
			const uint8* raw = static_cast<const uint8*>(buffer->Data());
			LOG_INFO("Audio raw: %02x %02x %02x %02x %02x %02x %02x %02x "
				"%02x %02x %02x %02x %02x %02x %02x %02x",
				raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
				raw[8], raw[9], raw[10], raw[11], raw[12], raw[13], raw[14], raw[15]);
		}
	}

	// Copy target under lock, then post messages outside lock
	// to prevent deadlock with StopCapture → SetTarget(NULL)
	BLooper* target = NULL;
	{
		BAutolock lock(fTargetLock);
		target = fTarget;
	}

	if (target == NULL)
		return;

	// Push audio directly to the sink (bypasses message loop to prevent
	// buffer loss from queue congestion during video frame processing).
	// Raw PCM is forwarded as-is with its format; any conversion the
	// destination needs (e.g. float -> int16 for AVI) is the sink's job.
	size_t dataSize = buffer->SizeUsed();
	if (dataSize > 0) {
		BAutolock sinkLock(fSinkLock);
		if (fSink != NULL)
			fSink->WriteAudio(buffer->Data(), dataSize, fFormat.u.raw_audio);
	}

	bigtime_t now = system_time();

	// Throttle level updates
	if (now - fLastLevelTime < kLevelUpdateInterval)
		return;

	fLastLevelTime = now;

	// Calculate audio levels
	float left = 0.0f, right = 0.0f;
	_CalculateLevels(buffer->Data(), buffer->SizeUsed(), &left, &right);

	// Noise gate: very low threshold - only suppress near-zero USB noise
	// Previous 0.005 (-46 dB) was too aggressive, suppressing real quiet audio
	const float kNoiseGate = 0.001f;  // -60 dB
	if (left < kNoiseGate) left = 0.0f;
	if (right < kNoiseGate) right = 0.0f;

	// Exponential smoothing to prevent erratic jumps
	// (alpha = 0.4 means more responsive, ~60% of previous value retained)
	const float kSmoothing = 0.4f;
	fSmoothedLeft = fSmoothedLeft * (1.0f - kSmoothing) + left * kSmoothing;
	fSmoothedRight = fSmoothedRight * (1.0f - kSmoothing) + right * kSmoothing;

	// Log levels periodically for debugging
	if (++fLevelLogCount <= 5 || (fLevelLogCount % 200) == 0) {
		LOG_DEBUG("Audio level: raw L=%.4f R=%.4f, smoothed L=%.4f R=%.4f (fmt=%u)",
			left, right, fSmoothedLeft, fSmoothedRight,
			(unsigned)fFormat.u.raw_audio.format);
	}

	if (target != NULL) {
		BMessage msg(fLevelMessage);
		msg.AddFloat("left", fSmoothedLeft);
		msg.AddFloat("right", fSmoothedRight);
		target->PostMessage(&msg);
	}
}


uint8*
AudioConsumer::_SwapBuffer(size_t bytes)
{
	if (bytes > fSwapScratchSize) {
		delete[] fSwapScratch;
		fSwapScratch = new uint8[bytes];
		fSwapScratchSize = bytes;
	}
	return fSwapScratch;
}


void
AudioConsumer::_CalculateLevels(const void* data, size_t size,
	float* outLeft, float* outRight)
{
	*outLeft = 0.0f;
	*outRight = 0.0f;

	if (data == NULL || size == 0)
		return;

	uint32 format = fFormat.u.raw_audio.format;
	int32 channels = fFormat.u.raw_audio.channel_count;

	if (channels <= 0)
		channels = 1;  // Default to mono, not stereo

	switch (format) {
		case media_raw_audio_format::B_AUDIO_UCHAR:
		{
			size_t samples = size / sizeof(uint8);
			_CalculateLevelsTyped(static_cast<const uint8*>(data),
				samples, channels, (uint8)128, outLeft, outRight);
			break;
		}

		case media_raw_audio_format::B_AUDIO_SHORT:
		{
			size_t samples = size / sizeof(int16);
			uint32 byteOrder = fFormat.u.raw_audio.byte_order;

			// Check if byte swap is needed
			// Haiku x86 is little-endian (B_MEDIA_LITTLE_ENDIAN = 2)
			if (byteOrder == B_MEDIA_BIG_ENDIAN) {
				// Swap bytes for each int16 sample before computing levels
				// Work on a reusable copy to avoid modifying the buffer
				int16* swapped = reinterpret_cast<int16*>(
					_SwapBuffer(samples * sizeof(int16)));
				const uint8* raw = static_cast<const uint8*>(data);
				for (size_t i = 0; i < samples; i++) {
					swapped[i] = (int16)((raw[i * 2 + 1]) | (raw[i * 2] << 8));
				}
				_CalculateLevelsTyped(swapped, samples, channels,
					(int16)32767, outLeft, outRight);
			} else {
				_CalculateLevelsTyped(static_cast<const int16*>(data),
					samples, channels, (int16)32767, outLeft, outRight);
			}
			break;
		}

		case media_raw_audio_format::B_AUDIO_INT:
		{
			size_t samples = size / sizeof(int32);
			uint32 byteOrder = fFormat.u.raw_audio.byte_order;

			if (byteOrder == B_MEDIA_BIG_ENDIAN) {
				int32* swapped = reinterpret_cast<int32*>(
					_SwapBuffer(samples * sizeof(int32)));
				const uint8* raw = static_cast<const uint8*>(data);
				for (size_t i = 0; i < samples; i++) {
					size_t o = i * 4;
					swapped[i] = (int32)((raw[o + 3]) | (raw[o + 2] << 8) |
						(raw[o + 1] << 16) | (raw[o] << 24));
				}
				_CalculateLevelsTyped(swapped, samples, channels,
					(int32)2147483647, outLeft, outRight);
			} else {
				_CalculateLevelsTyped(static_cast<const int32*>(data),
					samples, channels, (int32)2147483647, outLeft, outRight);
			}
			break;
		}

		case media_raw_audio_format::B_AUDIO_FLOAT:
		{
			const float* samples = static_cast<const float*>(data);
			size_t sampleCount = size / sizeof(float);
			size_t frameCount = sampleCount / channels;

			// Byte-swap floats if big-endian
			uint32 byteOrder = fFormat.u.raw_audio.byte_order;
			if (byteOrder == B_MEDIA_BIG_ENDIAN) {
				float* swapped = reinterpret_cast<float*>(
					_SwapBuffer(sampleCount * sizeof(float)));
				const uint8* raw = static_cast<const uint8*>(data);
				for (size_t i = 0; i < sampleCount; i++) {
					uint32 v = (uint32)((raw[i*4+3]) | (raw[i*4+2]<<8) |
						(raw[i*4+1]<<16) | (raw[i*4]<<24));
					memcpy(&swapped[i], &v, sizeof(float));
				}
				samples = swapped;
			}

			if (frameCount > 0) {
				// Compute DC offset
				double dcLeft = 0.0, dcRight = 0.0;
				for (size_t i = 0; i < frameCount; i++) {
					dcLeft += samples[i * channels];
					if (channels > 1)
						dcRight += samples[i * channels + 1];
				}
				dcLeft /= frameCount;
				dcRight /= frameCount;

				// RMS with DC removal
				double sumLeft = 0.0, sumRight = 0.0;
				for (size_t i = 0; i < frameCount; i++) {
					double left = samples[i * channels] - dcLeft;
					sumLeft += left * left;
					if (channels > 1) {
						double right = samples[i * channels + 1] - dcRight;
						sumRight += right * right;
					}
				}
				*outLeft = (float)sqrt(sumLeft / frameCount);
				*outRight = channels > 1 ?
					(float)sqrt(sumRight / frameCount) : *outLeft;
			}
			break;
		}

		default:
			// Unknown format - return zero
			break;
	}
}


template<typename T>
void
AudioConsumer::_CalculateLevelsTyped(const T* data, size_t samples,
	int32 channels, T maxValue, float* outLeft, float* outRight)
{
	if (samples == 0)
		return;

	size_t frameCount = samples / channels;
	if (frameCount == 0)
		return;

	// First pass: compute DC offset (mean) per channel
	double dcLeft = 0.0, dcRight = 0.0;
	for (size_t i = 0; i < frameCount; i++) {
		dcLeft += (double)data[i * channels];
		if (channels > 1)
			dcRight += (double)data[i * channels + 1];
	}
	dcLeft /= frameCount;
	dcRight /= frameCount;

	// Second pass: compute RMS with DC offset removed
	// This correctly handles constant DC values (like 0x8000) as silence
	double sumLeft = 0.0, sumRight = 0.0;
	for (size_t i = 0; i < frameCount; i++) {
		double left = ((double)data[i * channels] - dcLeft) / maxValue;
		sumLeft += left * left;

		if (channels > 1) {
			double right = ((double)data[i * channels + 1] - dcRight) / maxValue;
			sumRight += right * right;
		}
	}

	*outLeft = (float)sqrt(sumLeft / frameCount);
	*outRight = channels > 1 ? (float)sqrt(sumRight / frameCount) : *outLeft;
}
