// Copyright (c) 2018-2026 by Jürgen Moßgraber (www.mossgrabers.de)
// Licensed under LGPLv3 - http://www.gnu.org/licenses/lgpl-3.0.txt


#include <chrono>
#include <thread>
#include "ReaDebug.h"
#include "DrivenByMossSurface.h"

// Singleton, deleted from Reaper
DrivenByMossSurface* surfaceInstance = nullptr;


/**
 * Constructor.
 */
DISABLE_WARNING_NO_REF_TO_UNIQUE_PTR
DrivenByMossSurface::DrivenByMossSurface(std::unique_ptr<JvmManager>& aJvmManager, midi_Output* (*aGetMidiOutput)(int idx)) : jvmManager(aJvmManager), GetMidiOutput(aGetMidiOutput), model(functionExecutor)
{
	ReaDebug::setModel(&model);
}


/**
 * Destructor. Note: delete is called from Reaper on shutdown, no need to do it ourselves!
 */
DrivenByMossSurface::~DrivenByMossSurface()
{
	// Do not destroy the JVM if this is not a real shutdown (= when triggered from closing the configuration dialog)
	if (this->isShutdown)
	{
		if (jvmManager)
			jvmManager.reset();
	}

	// Null global variables
	ReaDebug::setModel(nullptr);
	surfaceInstance = nullptr;
}


#ifdef __APPLE__
#include <CoreMIDI/CoreMIDI.h>
#include <atomic>
#include <cctype>
#include <string>
#include <vector>

namespace
{
	struct ShutdownMessage
	{
		uint32_t deviceId;
		bool sysex;
		std::vector<uint8_t> bytes;
	};

	std::string NormalizeName(const std::string& name)
	{
		std::string out;
		for (const char c: name)
			if (std::isalnum(static_cast<unsigned char>(c)))
				out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return out;
	}

	std::string EndpointName(MIDIEndpointRef endpoint, CFStringRef property)
	{
		CFStringRef value = nullptr;
		std::string out;
		if (MIDIObjectGetStringProperty(endpoint, property, &value) == noErr && value != nullptr)
		{
			char buffer[256];
			if (CFStringGetCString(value, buffer, sizeof(buffer), kCFStringEncodingUTF8))
				out = buffer;
			CFRelease(value);
		}
		return out;
	}

	// The CoreMIDI destination whose name is contained in the name REAPER gives its output
	// ("Native Instruments - KONTROL S49 MK3 - DAW" contains "KONTROL S49 MK3 DAW").
	MIDIEndpointRef FindDestination(const std::string& reaperName)
	{
		const std::string wanted = NormalizeName(reaperName);
		MIDIEndpointRef best = 0;
		size_t bestLength = 0;
		const ItemCount count = MIDIGetNumberOfDestinations();
		for (ItemCount i = 0; i < count; i++)
		{
			const MIDIEndpointRef endpoint = MIDIGetDestination(i);
			{
				const std::string name = NormalizeName(EndpointName(endpoint, kMIDIPropertyDisplayName));
				if (!name.empty() && wanted.find(name) != std::string::npos && name.length() > bestLength)
				{
					best = endpoint;
					bestLength = name.length();
				}
			}
		}
		return best;
	}

	void SysexDone(MIDISysexSendRequest* request)
	{
		static_cast<std::atomic<bool>*>(request->completionRefCon)->store(true);
	}
}

/**
 * On shutdown REAPER ends the process right after the exit callback, and its own output object gives no
 * way to know when a message has left. So the messages go straight to the keyboard's CoreMIDI port: the
 * SysEx is sent first and its completion callback is awaited, then the short messages (the goodbye last)
 * are handed to the MIDI server, which keeps running after REAPER has gone.
 * Returns true if every message was delivered this way.
 */
bool DrivenByMossSurface::SendShutdownMessagesDirect()
{
	std::vector<ShutdownMessage> messages;
	std::unique_ptr<MidiSyx1k> m1k;
	while ((m1k = this->outgoingMidiQueue1k.pop()) != nullptr)
		messages.push_back({ m1k->deviceId, true, std::vector<uint8_t>(m1k->data, m1k->data + m1k->size) });
	std::unique_ptr<MidiSyx64k> m64;
	while ((m64 = this->outgoingMidiQueue64k.pop()) != nullptr)
		messages.push_back({ m64->deviceId, true, std::vector<uint8_t>(m64->data, m64->data + m64->size) });
	std::unique_ptr<Midi3> m3;
	while ((m3 = this->outgoingMidiQueue3.pop()) != nullptr)
		messages.push_back({ m3->deviceId, false, { m3->status, m3->data1, m3->data2 } });
	if (messages.empty())
		return true;

	MIDIClientRef client = 0;
	MIDIPortRef port = 0;
	bool direct = MIDIClientCreate(CFSTR("DrivenByMoss shutdown"), nullptr, nullptr, &client) == noErr &&
		MIDIOutputPortCreate(client, CFSTR("DrivenByMoss shutdown out"), &port) == noErr;

	std::vector<std::atomic<bool>> done(messages.size());
	std::vector<MIDISysexSendRequest> requests(messages.size());
	bool allDirect = direct;
	for (size_t i = 0; i < messages.size(); i++)
	{
		const ShutdownMessage& message = messages[i];
		MIDIEndpointRef destination = 0;
		if (direct)
		{
			char name[256] = {};
			if (GetMIDIOutputNameNoAlias(static_cast<int>(message.deviceId), name, sizeof(name)))
				destination = FindDestination(name);
			if (destination == 0 && GetMIDIOutputName(static_cast<int>(message.deviceId), name, sizeof(name)))
				destination = FindDestination(name);
		}
		bool sent = false;
		if (destination != 0 && message.sysex)
		{
			done[i].store(false);
			requests[i] = {};
			requests[i].destination = destination;
			requests[i].data = message.bytes.data();
			requests[i].bytesToSend = static_cast<UInt32>(message.bytes.size());
			requests[i].completionProc = SysexDone;
			requests[i].completionRefCon = &done[i];
			sent = MIDISendSysex(&requests[i]) == noErr;
			// Wait for the system to report the SysEx as sent (bounded, so a stuck port cannot hold REAPER)
			for (int waited = 0; sent && !done[i].load() && waited < 1000; waited++)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			sent = sent && done[i].load();
		}
		else if (destination != 0)
		{
			Byte buffer[64];
			MIDIPacketList* list = reinterpret_cast<MIDIPacketList*>(buffer);
			MIDIPacket* packet = MIDIPacketListInit(list);
			packet = MIDIPacketListAdd(list, sizeof(buffer), packet, 0, message.bytes.size(), message.bytes.data());
			sent = packet != nullptr && MIDISend(port, destination, list) == noErr;
		}
		if (!sent)
		{
			// Not found or refused: through REAPER's own output
			allDirect = false;
			if (message.sysex)
				HandleSysex(message.deviceId, message.bytes.data(), static_cast<uint32_t>(message.bytes.size()));
			else
				HandleShortMidi(message.deviceId, message.bytes[0], message.bytes[1], message.bytes[2]);
		}
	}
	if (client != 0)
		MIDIClientDispose(client);
	return allDirect;
}
#else
bool DrivenByMossSurface::SendShutdownMessagesDirect()
{
	this->SendMIDIEventsToOutputs(true);
	return false;
}
#endif

void DrivenByMossSurface::Shutdown()
{
	this->isShutdown = true;

	try
	{
		// Send final cleanup
		if (jvmManager)
			jvmManager->ShutdownControllers();

		// SysEx first: the controllers clear their displays with SysEx and then say goodbye with a short
		// message. In queue order the goodbye would go out first and the keyboard would keep the old display.
		// REAPER ends the process right after this callback, so the messages must be out before it returns.
		if (!this->SendShutdownMessagesDirect())
		{
			// No direct delivery (not macOS, or the CoreMIDI port was not found): REAPER's output offers no
			// way to see when a message has left, so wait a little.
			this->SendMIDIEventsToOutputs(true);
			std::this_thread::sleep_for(std::chrono::milliseconds(400));
		}
	}
	catch (...)
	{
		ReaDebug() << "Could not update device.";
	}
}


const char* DrivenByMossSurface::GetTypeString() noexcept
{
	return "DrivenByMoss4Reaper";
}


const char* DrivenByMossSurface::GetDescString() noexcept
{
	return "DrivenByMoss4Reaper - Supports lot's of surfaces...";
}


const char* DrivenByMossSurface::GetConfigString() noexcept
{
	// String must not be empty or otherwise the surface is not instantiated on startup
	return "empty";
}


/**
 * The control surface callback function for updating the device. Called 30x/sec or so.
 */
void DrivenByMossSurface::Run()
{
	if (this->jvmManager == nullptr || !this->jvmManager->IsRunning() || this->isShutdown)
		return;

	// Infrastructure needs to startup here to ensure that the Reaper audio layer is up 
	// and running otherwise there might be a deadlock on Macos
	if (!this->isInfrastructureUp)
	{
		if (Audio_IsRunning() == 0)
			return;
		const std::lock_guard<std::mutex> lock(this->startInfrastructureMutex);
		if (!this->isInfrastructureUp)
		{
			this->jvmManager->StartInfrastructure();
			this->isInfrastructureUp = true;
		}
	}

	try
	{
		this->SendMIDIEventsToJava();
		surfaceInstance->SendMIDIEventsToOutputs();
		this->functionExecutor.ExecuteFunctions();
	}
	catch (const std::exception& ex)
	{
		ReaDebug() << "Could not update device: " << ex.what();
	}
	catch (...)
	{
		ReaDebug() << "Could not update device.";
	}

	this->oscParser.GetActionProcessor().CheckActionSelection();

	// Only update each 2nd call (about 60ms)
	this->updateModel = !this->updateModel;
	if (!this->updateModel)
		return;

	std::string data = this->CollectData(this->model.ShouldDump());
	if (data.length() > 0)
		this->jvmManager.get()->UpdateModel(data);
}


void DrivenByMossSurface::SetTrackListChange() noexcept
{
	// Not used
}

void DrivenByMossSurface::SetSurfaceVolume(MediaTrack* trackid, double volume) noexcept
{
	// Not used
}

void DrivenByMossSurface::SetSurfacePan(MediaTrack* trackid, double pan) noexcept
{
	// Not used
}

void DrivenByMossSurface::SetSurfaceMute(MediaTrack* trackid, bool mute) noexcept
{
	// Not used
}

void DrivenByMossSurface::SetSurfaceSelected(MediaTrack* trackid, bool selected) noexcept
{
	// Not used
}

void DrivenByMossSurface::SetSurfaceSolo(MediaTrack* trackid, bool solo) noexcept
{
	// Not used
}

void DrivenByMossSurface::SetSurfaceRecArm(MediaTrack* trackid, bool recarm) noexcept
{
	// Not used
}

void DrivenByMossSurface::SetPlayState(bool play, bool pause, bool rec) noexcept
{
	// Not used
}

void DrivenByMossSurface::SetRepeatState(bool rep) noexcept
{
	// Not used
}

void DrivenByMossSurface::SetTrackTitle(MediaTrack* trackid, const char* title) noexcept
{
	// Not used
}

bool DrivenByMossSurface::GetTouchState(MediaTrack* trackid, int isPan)
{
	if (trackid == GetMasterTrack(ReaperUtils::GetProject()))
		return isPan ? model.isMasterPanTouch : model.isMasterVolumeTouch;

	const int position = static_cast<int>(GetMediaTrackInfo_Value(trackid, "IP_TRACKNUMBER")) - 1;
	if (position < 0)
		return false;

	const std::unique_ptr<Track>& trackPtr = model.GetTrack(position);
	return isPan ? trackPtr->isPanTouch : trackPtr->isVolumeTouch;
}

void DrivenByMossSurface::SetAutoMode(int mode) noexcept
{
	// Not used
}


void DrivenByMossSurface::ResetCachedVolPanStates() noexcept
{
	// Not used
}


void DrivenByMossSurface::OnTrackSelection(MediaTrack* trackid) noexcept
{
	// Not used
}


void DrivenByMossSurface::SendMIDIEventsToJava()
{
	if (this->isShutdown)
		return;

	// Satisfy the C API
	DISABLE_WARNING_ARRAY_POINTER_DECAY

	// --- 3‑byte messages ----------------------------------------
	std::unique_ptr<Midi3> m3;
	while ((m3 = this->incomingMidiQueue3.pop()) != nullptr)
	{
		uint8_t raw[3] = { m3->status, m3->data1, m3->data2 };
		jvmManager->OnMIDIEvent(m3->deviceId, raw, 3);
	}

	// --- SysEx ≤ 1 024 ------------------------------------------
	std::unique_ptr<MidiSyx1k> m1k;
	while ((m1k = this->incomingMidiQueue1k.pop()) != nullptr)
		jvmManager->OnMIDIEvent(m1k->deviceId, m1k->data, m1k->size);

	// --- SysEx ≤ 65 536 -----------------------------------------
	std::unique_ptr <MidiSyx64k> m64k;
	while ((m64k = this->incomingMidiQueue64k.pop()) != nullptr)
		jvmManager->OnMIDIEvent(m64k->deviceId, m64k->data, m64k->size);
}


void DrivenByMossSurface::SendMIDIEventsToOutputs(bool sysexFirst)
{
	// Satisfy the C API
	DISABLE_WARNING_ARRAY_POINTER_DECAY

	// ---------- 3‑byte ----------
	std::unique_ptr<Midi3> m3;
	if (!sysexFirst)
	{
		while ((m3 = this->outgoingMidiQueue3.pop()) != nullptr)
			HandleShortMidi(m3->deviceId, m3->status, m3->data1, m3->data2);
	}

	// ---------- ≤ 1 024 ----------
	std::unique_ptr<MidiSyx1k> m1k;
	while ((m1k = this->outgoingMidiQueue1k.pop()) != nullptr)
		HandleSysex(m1k->deviceId, m1k->data, m1k->size);

	// ---------- ≤ 65 536 ----------
	std::unique_ptr<MidiSyx64k> m64;
	while ((m64 = this->outgoingMidiQueue64k.pop()) != nullptr)
		HandleSysex(m64->deviceId, m64->data, m64->size);

	// The short messages after the SysEx when asked to (on shutdown)
	if (sysexFirst)
	{
		while ((m3 = this->outgoingMidiQueue3.pop()) != nullptr)
			HandleShortMidi(m3->deviceId, m3->status, m3->data1, m3->data2);
	}
}


void DrivenByMossSurface::HandleShortMidi(uint32_t deviceId, uint8_t status, uint8_t data1, uint8_t data2)
{
	midi_Output* midiout = GetMidiOutput(deviceId);
	if (midiout == nullptr)
		return;

	MIDI_event_t event{};
	event.frame_offset = 0;
	event.size = 3;
	event.midi_message[0] = status;
	event.midi_message[1] = data1;
	event.midi_message[2] = data2;
	midiout->SendMsg(&event, -1);
}


void DrivenByMossSurface::HandleSysex(uint32_t deviceId, const uint8_t* data, uint32_t size)
{
	midi_Output* midiout = GetMidiOutput(deviceId);
	if (midiout == nullptr)
		return;

	// Dynamically allocate memory for the MIDI_event_t and the data
	// Subtract 4 because MIDI_event_t already includes the first 4 bytes
	size_t eventSize = sizeof(MIDI_event_t);
	if (size > 4)
	{
		eventSize += size;
		eventSize -= 4;
	}

	std::vector<std::uint8_t> buffer(eventSize);
	// Cannot avoid this
	DISABLE_WARNING_REINTERPRET_CAST
	auto* evt = reinterpret_cast<MIDI_event_t*>(buffer.data());

	evt->frame_offset = 0;
	evt->size = size;
	// Both have to be like this to fulfil the C API
	DISABLE_WARNING_ARRAY_POINTER_DECAY
	DISABLE_WARNING_BUFFER_OVERFLOW
	std::memcpy(evt->midi_message, data, size);

	midiout->SendMsg(evt, -1);
}