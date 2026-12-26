// SPDX-License-Identifier: GPL-3.0+

#include "pcsx2/PrecompiledHeader.h"
#include "common/Error.h"
#include "common/ScopedGuard.h"
#include "pcsx2/MTGS.h"
#include "pcsx2/Recording/PadData.h"
#include "pcsx2/SPU2/spu2.h"
#include "pcsx2/VMManager.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace GSRunner
{
	// The SPU2 mixer and command loop run on the same CPU thread.
	static std::vector<s16> s_audio;
	static bool s_overflow;

	static void CaptureAudio(const float* samples, u32 count)
	{
		// Bound the response even if a game changes its video timing.
		if (s_audio.size() + count > 2 * SPU2::SAMPLE_RATE * 30)
		{
			s_overflow = true;
			return;
		}
		for (u32 i = 0; i < count; i++)
			s_audio.push_back(static_cast<s16>(std::clamp(samples[i], -1.0f, 1.0f) * 32767.0f));
	}

	static bool WriteObservation()
	{
		std::vector<u32> pixels;
		u32 width = 0;
		u32 height = 0;
		// No texture is available during early boot. Report an empty frame in that case.
		MTGS::SaveMemorySnapshot(0, 0, true, false, &width, &height, &pixels);
		const std::array<u32, 4> header = {width, height, SPU2::GetConsoleSampleRate(), static_cast<u32>(s_audio.size())};
		return std::fwrite(header.data(), sizeof(u32), header.size(), stdout) == header.size() &&
		       (pixels.empty() || std::fwrite(pixels.data(), sizeof(u32), pixels.size(), stdout) == pixels.size()) &&
		       (s_audio.empty() || std::fwrite(s_audio.data(), sizeof(s16), s_audio.size(), stdout) == s_audio.size()) &&
		       std::fflush(stdout) == 0;
	}

	int RunHeadless(const VMBootParameters& params)
	{
#ifdef _WIN32
		if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1)
			return EXIT_FAILURE;
#endif
		ScopedGuard stop_cpu = [] { VMManager::Internal::CPUThreadShutdown(); };
		if (!VMManager::Internal::CPUThreadInitialize())
			return EXIT_FAILURE;
		VMManager::ApplySettings();

		Error error;
		if (VMManager::Initialize(params, &error) != VMBootResult::StartupSuccess)
		{
			std::fprintf(stderr, "Boot failed: %s\n", error.GetDescription().c_str());
			return EXIT_FAILURE;
		}

		SPU2::SetSampleCallback(CaptureAudio);
		ScopedGuard stop_vm = [] {
			SPU2::SetSampleCallback(nullptr);
			VMManager::Shutdown(false);
		};

		if (std::fwrite("PS2\x01", 1, 4, stdout) != 4 || std::fflush(stdout) != 0)
			return EXIT_FAILURE;

		// Each request contains a little-endian frame count and a PCSX2 recording pad packet.
		// Wait while paused, so agent inference latency never advances the game.
		for (;;)
		{
			u16 frames;
			const size_t bytes = std::fread(&frames, 1, sizeof(frames), stdin);
			if (bytes == 0 && std::feof(stdin))
				return EXIT_SUCCESS;

			std::array<u8, 18> input;
			if (bytes != sizeof(frames) || frames == 0 || frames > 600 ||
				std::fread(input.data(), 1, input.size(), stdin) != input.size())
			{
				std::fprintf(stderr, "Invalid or incomplete step request.\n");
				return EXIT_FAILURE;
			}

			PadData(0, 0, input).OverrideActualController();
			s_audio.clear();
			s_overflow = false;
			VMManager::FrameAdvance(frames);
			while (VMManager::GetState() == VMState::Running)
				VMManager::Execute();

			if (VMManager::GetState() != VMState::Paused || s_overflow)
			{
				std::fprintf(stderr, "Step interrupted or audio capture exceeded the 30 second limit.\n");
				return EXIT_FAILURE;
			}
			if (!WriteObservation())
				return EXIT_FAILURE;
		}
	}
} // namespace GSRunner
