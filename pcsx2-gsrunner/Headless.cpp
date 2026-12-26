// SPDX-License-Identifier: GPL-3.0+

#include "pcsx2/PrecompiledHeader.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/ScopedGuard.h"
#include "pcsx2/DebugTools/Breakpoints.h"
#include "pcsx2/DebugTools/MIPSAnalyst.h"
#include "pcsx2/Host.h"
#include "pcsx2/MemoryTypes.h"
#include "pcsx2/MTGS.h"
#include "pcsx2/PINE.h"
#include "pcsx2/Recording/PadData.h"
#include "pcsx2/SIO/Memcard/MemoryCardFile.h"
#include "pcsx2/SPU2/spu2.h"
#include "pcsx2/VMManager.h"

#include "fmt/format.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <semaphore>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace GSRunner
{
	// Both the pipe reader and PINE can submit work while the VM is paused.
	// Only the emulation thread touches VM state, including during a restore.
	static std::thread::id s_cpu_thread;
	static std::mutex s_mutex;
	static std::condition_variable s_ready;
	static std::deque<std::function<void()>> s_tasks;
	static bool s_stopping = false;

	void DispatchHeadless(std::function<void()> function, bool block)
	{
		if (std::this_thread::get_id() == s_cpu_thread)
			return function();

		std::binary_semaphore done(0);
		{
			std::lock_guard lock(s_mutex);
			if (s_stopping)
				return;
			if (block)
			{
				s_tasks.emplace_back([task = std::move(function), &done] {
					task();
					done.release();
				});
			}
			else
				s_tasks.emplace_back(std::move(function));
		}
		s_ready.notify_one();
		if (block)
			done.acquire();
	}

	static void ProcessTasks()
	{
		std::unique_lock lock(s_mutex);
		for (;;)
		{
			s_ready.wait(lock, [] { return s_stopping || !s_tasks.empty(); });
			if (s_tasks.empty())
				return;

			auto task = std::move(s_tasks.front());
			s_tasks.pop_front();
			lock.unlock();
			task();
			lock.lock();
		}
	}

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

	// Reserve an invalid frame count for control packets. Regular pad packets
	// and their image/audio replies keep their original wire format.
	static constexpr u16 CONTROL = 0xffff;
	static constexpr u32 MAX_TRANSFER = 32 * 1024 * 1024;

	enum class Command : u8
	{
		Save = 1,
		Load,
		Read,
		Write,
		Registers,
		Disassemble,
		AddBreakpoint,
		RemoveBreakpoint,
		WatchRead,
		WatchWrite,
		WatchBoth,
		RemoveWatch,
		Clear,
		Run,
		StepInto,
		Status,
		Reset,
	};

	struct Request
	{
		Command command;
		u8 cpu;
		u32 address;
		u32 count;
		std::string payload;
	};

	static bool Reply(std::string_view data = {}, bool failed = false)
	{
		const std::array<u32, 2> header = {failed ? 1u : 0u, static_cast<u32>(data.size())};
		return std::fwrite(header.data(), sizeof(u32), header.size(), stdout) == header.size() &&
		       (data.empty() || std::fwrite(data.data(), 1, data.size(), stdout) == data.size()) &&
		       std::fflush(stdout) == 0;
	}

	static bool Fail(std::string_view message)
	{
		return Reply(message, true);
	}

	static std::string s_stop_reason = "boot";

	void ResetDebugStop(std::string reason)
	{
		s_stop_reason = std::move(reason);
		CBreakPoints::SetBreakpointTriggered(false);
		for (auto cpu : DEBUG_CPUS)
			CBreakPoints::SetSkipFirst(cpu, 0);
	}

	static std::string Status()
	{
		return fmt::format("{} {} {}", s_stop_reason, r5900Debug.getPC(), r3000Debug.getPC());
	}

	static bool Advance(u32 frames)
	{
		// CPU execution and watchpoint hits share the same debugger pause flag.
		// Compare the counters to identify the range which actually triggered.
		const std::array before = {CBreakPoints::GetMemChecks(BREAKPOINT_EE), CBreakPoints::GetMemChecks(BREAKPOINT_IOP)};
		s_audio.clear();
		s_overflow = false;
		VMManager::FrameAdvance(frames);
		while (VMManager::GetState() == VMState::Running)
			VMManager::Execute();

		s_stop_reason = "frames";
		if (CBreakPoints::GetBreakpointTriggered())
		{
			const auto cpu = CBreakPoints::GetBreakpointTriggeredCpu();
			const u32 pc = DebugInterface::get(cpu).getPC();
			const char* name = cpu == BREAKPOINT_EE ? "ee" : "iop";
			const char* reason = CBreakPoints::IsSteppingBreakPoint(cpu, pc) ? "step" : "breakpoint";
			s_stop_reason = fmt::format("{}:{}", reason, name);
			const auto& prior = before[cpu == BREAKPOINT_EE ? 0 : 1];
			const auto after = CBreakPoints::GetMemChecks(cpu);
			for (size_t i = 0; i < after.size() && i < prior.size(); ++i)
			{
				if (after[i].totalHits != prior[i].totalHits)
				{
					s_stop_reason = fmt::format("watchpoint:{}:{}:{}", name, after[i].start, after[i].end - after[i].start);
					break;
				}
			}
			CBreakPoints::SetBreakpointTriggered(false);
			CBreakPoints::SetSkipFirst(cpu, pc);
		}
		return VMManager::GetState() == VMState::Paused && !s_overflow;
	}

	static bool StepInto(DebugInterface& cpu)
	{
		// Match the desktop debugger's step-into semantics, including delay slots.
		const auto type = cpu.getCpuType();
		const u32 pc = cpu.getPC();
		if (!cpu.isValidAddress(pc))
			return Fail("Cannot decode the current instruction");
		const auto info = MIPSAnalyst::GetOpcodeInfo(&cpu, pc);
		u32 next = pc + 4;
		if (info.isBranch)
			next = (info.isConditional && !info.conditionMet) ? pc + 8 : info.branchTarget;
		if (info.isSyscall)
			next = info.branchTarget;

		CBreakPoints::SetSkipFirst(type, pc);
		if (!CBreakPoints::IsAddressBreakPoint(type, next))
			CBreakPoints::AddBreakPoint(type, next, true, true, true);
		ScopedGuard cleanup = [] { CBreakPoints::ClearTemporaryBreakPoints(); };
		if (!Advance(2) || s_stop_reason == "frames")
			return Fail("Step target was not reached within two video frames");
		return Reply(Status());
	}

	static bool StateCommand(const Request& request)
	{
		const bool slot = request.payload.empty();
		const char* path = request.payload.c_str();
		if (slot && request.address > 255)
			return Fail("Invalid save slot");
		if (!slot && (request.payload.find('\0') != std::string::npos || !VMManager::IsSaveStateFileName(path)))
			return Fail("Expected a .p2s file");

		VMManager::WaitForSaveStateFlush();
		if (request.command == Command::Save)
		{
			std::string failure;
			auto on_error = [&](const std::string& message) { failure = message; };
			if (slot)
				VMManager::SaveStateToSlot(request.address, false, on_error);
			else
				VMManager::SaveState(path, false, false, on_error);
			return failure.empty() ? Reply() : Fail(failure);
		}

		if (!slot && !FileSystem::FileExists(path))
			return Fail("State file does not exist");
		Error error;
		const bool loaded = slot ? VMManager::LoadStateFromSlot(request.address, false, &error) :
		                           VMManager::LoadState(path, &error);
		if (!loaded)
			return Fail(error.GetDescription());
		return Reply();
	}

	static bool Registers(DebugInterface& cpu, u32 category)
	{
		if (category >= static_cast<u32>(cpu.getRegisterCategoryCount()))
			return Fail("Unknown register group for this CPU");
		std::string text;
		for (int i = 0; i < cpu.getRegisterCount(category); i++)
		{
			const u128 value = cpu.getRegister(category, i);
			fmt::format_to(std::back_inserter(text), "{} {:016x}{:016x}\n",
				cpu.getRegisterName(category, i), value._u64[1], value._u64[0]);
		}
		return Reply(text);
	}

	static bool Disassemble(DebugInterface& cpu, u32 address, u32 count)
	{
		if ((address & 3) || count == 0 || count > 4096 || address > UINT32_MAX - (count - 1) * 4)
			return Fail("Expected an aligned address and 1 to 4096 instructions");
		std::string text;
		for (u32 i = 0; i < count; i++, address += 4)
		{
			bool valid = false;
			const u32 instruction = cpu.Read32(address, &valid);
			if (!valid)
				return Fail("Unmapped instruction address");
			fmt::format_to(std::back_inserter(text), "{:08x} {:08x} {}\n", address, instruction, cpu.disasm(address, false));
		}
		return Reply(text);
	}

	static bool Control(const Request& request)
	{
		if (request.cpu != BREAKPOINT_EE && request.cpu != BREAKPOINT_IOP)
			return Fail("Unknown CPU");
		const auto type = static_cast<BreakPointCpu>(request.cpu);
		auto& cpu = DebugInterface::get(type);
		const u32 address = request.address;
		const u32 count = request.count;
		const u32 limit = type == BREAKPOINT_EE ? Ps2MemSize::ExposedRam : Ps2MemSize::ExposedIopRam;
		const bool in_ram = address < limit && count > 0 && count <= limit - address;
		switch (request.command)
		{
			case Command::Save:
			case Command::Load:
				return StateCommand(request);
			case Command::Read:
			case Command::Write:
			{
				if (!in_ram || count > MAX_TRANSFER)
					return Fail("Transfer outside main RAM");
				u8* ram = type == BREAKPOINT_EE ? eeMem->Main : iopMem->Main;
				if (request.command == Command::Read)
					return Reply(std::string_view(reinterpret_cast<const char*>(ram + address), count));
				if (count != request.payload.size())
					return Fail("Incorrect write length");
				std::memcpy(ram + address, request.payload.data(), count);
				// The edited range may contain compiled instructions.
				CBreakPoints::Update(type);
				return Reply();
			}
			case Command::Registers:
				return Registers(cpu, address);
			case Command::Disassemble:
				return Disassemble(cpu, address, count);
			case Command::AddBreakpoint:
			case Command::RemoveBreakpoint:
				if (address & 3)
					return Fail("Unaligned breakpoint");
				if (request.command == Command::AddBreakpoint)
					CBreakPoints::AddBreakPoint(type, address);
				else
					CBreakPoints::RemoveBreakPoint(type, address);
				return Reply();
			case Command::WatchRead:
			case Command::WatchWrite:
			case Command::WatchBoth:
			case Command::RemoveWatch:
			{
				if (!in_ram)
					return Fail("Watchpoint outside main RAM");
				const u32 end = address + count;
				CBreakPoints::RemoveMemCheck(type, address, end);
				if (request.command != Command::RemoveWatch)
				{
					MemCheckCondition mask = MEMCHECK_READWRITE;
					if (request.command == Command::WatchRead)
						mask = MEMCHECK_READ;
					else if (request.command == Command::WatchWrite)
						mask = MEMCHECK_WRITE;
					CBreakPoints::AddMemCheck(type, address, end, mask, MEMCHECK_BREAK);
				}
				return Reply();
			}
			case Command::Clear:
				CBreakPoints::ClearAllBreakPoints();
				CBreakPoints::ClearAllMemChecks();
				return Reply();
			case Command::Run:
				if (count == 0 || count > 600)
					return Fail("Expected 1 to 600 frames");
				if (!Advance(count))
					return Fail("Execution interrupted");
				return Reply(Status());
			case Command::StepInto:
				return StepInto(cpu);
			case Command::Status:
				return Reply(Status());
			case Command::Reset:
				if (!VMManager::RequestReset())
					return Fail("Memory card busy");
				ResetDebugStop("reset");
				return Reply();
		}
		return Fail("Unknown control command");
	}

	static bool ReadControl()
	{
		u8 command;
		Request request;
		u32 size;
		if (std::fread(&command, 1, 1, stdin) != 1 || std::fread(&request.cpu, 1, 1, stdin) != 1 ||
			std::fread(&request.address, sizeof(u32), 1, stdin) != 1 ||
			std::fread(&request.count, sizeof(u32), 1, stdin) != 1 ||
			std::fread(&size, sizeof(u32), 1, stdin) != 1 || size > MAX_TRANSFER)
			return false;
		request.command = static_cast<Command>(command);
		request.payload.resize(size);
		if (size && std::fread(request.payload.data(), 1, size, stdin) != size)
			return false;

		bool ok = false;
		DispatchHeadless([&] { ok = Control(request); }, true);
		return ok;
	}

	static bool ReadCommands()
	{
		for (;;)
		{
			u16 frames;
			const size_t bytes = std::fread(&frames, 1, sizeof(frames), stdin);
			if (bytes == 0 && std::feof(stdin))
				return true;
			if (bytes != sizeof(frames))
				return false;
			if (frames == CONTROL)
			{
				if (!ReadControl())
					return false;
				continue;
			}

			std::array<u8, 18> input;
			if (frames == 0 || frames > 600 || std::fread(input.data(), 1, input.size(), stdin) != input.size())
				return false;
			bool ok = false;
			DispatchHeadless([&] {
				PadData(0, 0, input).OverrideActualController();
				ok = Advance(frames) && WriteObservation();
			},
				true);
			if (!ok)
				return false;
		}
	}

	int RunHeadless(const VMBootParameters& params, int pine_slot, bool cards)
	{
#ifdef _WIN32
		if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1)
			return EXIT_FAILURE;
#endif
		s_cpu_thread = std::this_thread::get_id();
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

		if (cards && !FileMcd_IsPresent(0, 0))
		{
			std::fprintf(stderr, "Unable to open player-one memory card.\n");
			return EXIT_FAILURE;
		}
		if (pine_slot)
		{
			if (!PINEServer::Initialize(pine_slot, true))
			{
				std::fprintf(stderr, "Unable to start PINE on slot %d.\n", pine_slot);
				return EXIT_FAILURE;
			}
			// Preserve the server when game settings are reloaded at ELF entry.
			Host::SetBaseBoolSettingValue("EmuCore", "EnablePINE", true);
			Host::SetBaseIntSettingValue("EmuCore", "PINESlot", pine_slot);
			EmuConfig.EnablePINE = true;
			EmuConfig.PINESlot = pine_slot;
		}

		bool ok = false;
		std::thread reader([&] {
			ok = std::fwrite("PS2\x01", 1, 4, stdout) == 4 && std::fflush(stdout) == 0 && ReadCommands();
			{
				std::lock_guard lock(s_mutex);
				s_stopping = true;
			}
			s_ready.notify_one();
		});
		ProcessTasks();
		reader.join();
		if (pine_slot)
			PINEServer::Deinitialize();
		if (!ok)
			std::fprintf(stderr, "Invalid or incomplete command, or interrupted emulation.\n");
		return ok ? EXIT_SUCCESS : EXIT_FAILURE;
	}
} // namespace GSRunner
