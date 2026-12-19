// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "SPU2/spu2thread.h"
#include "SPU2/defs.h"
#include "SPU2/spu2.h"
#include "IopDma.h"
#include "IopHw.h"
#include "R3000A.h"
#include "Host.h"
#include "common/Console.h"
#include "common/Threading.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace SPU2Thread
{
	namespace
	{
		enum class Cmd : u32
		{
			Target,       // cycle
			Write,        // cycle, a=rmem, b=value
			DMAWrite,     // cycle, a=core, b=payload offset (u16 units), c=size (u16 units)
			DMAInterrupt, // cycle, a=core
		};

		struct Command
		{
			u64 cycle;
			Cmd cmd;
			u32 a, b, c;
		};

		constexpr u32 kRingSize = 1 << 16; // commands (power of 2)
		constexpr u32 kRingMask = kRingSize - 1;
		constexpr u32 kPayloadWords = 1 << 21; // 4 MB of DMA payload, u16 units (power of 2)
		constexpr u32 kPayloadMask = kPayloadWords - 1;

		bool s_enabled = false;
		bool s_running = false;
		bool s_syncDebug = false; // PCSX2_SPU2_SYNC=1: drain after every push (isolates callback latency from replay bugs)
		thread_local bool t_onWorker = false;

		// Heap-allocated on purpose: a frontend may tear the process down
		// without closing the VM, and Threading::Thread asserts on a joinable
		// thread at static destruction.
		Threading::Thread* s_thread = nullptr;
		Threading::WorkSema s_sema;
		std::atomic_bool s_shutdown{false};

		// Command ring: EE thread writes, worker reads.
		Command* s_ring = nullptr;
		u16* s_payload = nullptr;
		alignas(__cachelinesize) std::atomic<u32> s_writePos{0};
		alignas(__cachelinesize) std::atomic<u32> s_readPos{0};
		alignas(__cachelinesize) u32 s_payloadWrite = 0; // EE-side cursor (u16 units)
		u64 s_lastTargetPublished = 0;

		// Worker -> EE callbacks.
		alignas(__cachelinesize) std::atomic<u32> s_pendingIrq{0};      // bit0: SPU2 IRQ, bit1/2: DMA4/DMA7 done
		std::atomic<u32> s_pendingCounter{0};                             // requested DMAICounter (0 = none)

		// Worker state.
		alignas(__cachelinesize) u64 s_workerNow = 0;
		std::vector<u16> s_dmaBuf[2]; // per-core copy of the last DMA write payload (ADMA keeps reading it)

		void WorkerLoop()
		{
			t_onWorker = true;
			Threading::SetNameOfCurrentThread("SPU2 Mixer");
			while (!s_shutdown.load(std::memory_order_acquire))
			{
				s_sema.WaitForWorkWithSpin();
				for (;;)
				{
					const u32 rp = s_readPos.load(std::memory_order_relaxed);
					if (rp == s_writePos.load(std::memory_order_acquire))
						break;
					const Command& c = s_ring[rp & kRingMask];
					s_workerNow = c.cycle;
					switch (c.cmd)
					{
						case Cmd::Target:
							TimeUpdate(c.cycle);
							break;
						case Cmd::Write:
							TimeUpdate(c.cycle);
							if (c.a >> 16 == 0x1f80)
								Cores[0].WriteRegPS1(c.a, static_cast<u16>(c.b));
							else
								SPU2_FastWrite(c.a, static_cast<u16>(c.b));
							break;
						case Cmd::DMAWrite:
						{
							TimeUpdate(c.cycle);
							std::vector<u16>& buf = s_dmaBuf[c.a];
							if (buf.size() < c.c)
								buf.resize(c.c);
							const u32 off = c.b & kPayloadMask;
							const u32 first = std::min(c.c, kPayloadWords - off);
							std::memcpy(buf.data(), &s_payload[off], first * sizeof(u16));
							if (first < c.c)
								std::memcpy(buf.data() + first, &s_payload[0], (c.c - first) * sizeof(u16));
							Cores[c.a].DoDMAwrite(buf.data(), c.c);
							break;
						}
						case Cmd::DMAInterrupt:
							TimeUpdate(c.cycle);
							if (c.a == 0)
								SPU2interruptDMA4();
							else
								SPU2interruptDMA7();
							break;
					}
					// Publish completion after the command's side effects.
					s_readPos.store(rp + 1, std::memory_order_release);
				}
			}
			t_onWorker = false;
		}

		void WaitIdle();

		__fi void Push(const Command& c)
		{
			const u32 wp = s_writePos.load(std::memory_order_relaxed);
			// Ring full: wait for the worker (it never blocks on us).
			while (wp - s_readPos.load(std::memory_order_acquire) >= kRingSize)
			{
				s_sema.NotifyOfWork();
				Threading::SpinWait();
			}
			s_ring[wp & kRingMask] = c;
			s_writePos.store(wp + 1, std::memory_order_release);
			s_sema.NotifyOfWork();
			if (s_syncDebug)
				WaitIdle();
		}

		void WaitIdle()
		{
			// All commands consumed and the worker has published the last one.
			const u32 wp = s_writePos.load(std::memory_order_relaxed);
			while (s_readPos.load(std::memory_order_acquire) != wp)
				Threading::SpinWait();
		}
	} // namespace

	bool Enabled() { return s_enabled && s_running; }
	bool OnWorker() { return t_onWorker; }
	u64 Now() { return t_onWorker ? s_workerNow : psxRegs.cycle; }
	bool ForceSynchronous()
	{
		// IsDMARead is set on the EE thread (drained) by DoDMAread and cleared
		// by the worker's FinishDMAread; a stale true only keeps us
		// synchronous a little longer.
		return s_running && (Cores[0].IsDMARead || Cores[1].IsDMARead);
	}

	void Start()
	{
		s_enabled = Host::GetBaseBoolSettingValue("SPU2", "ThreadedMixing", false);
		s_syncDebug = std::getenv("PCSX2_SPU2_SYNC") != nullptr;
		if (!s_enabled || s_running)
			return;
		if (!s_ring)
		{
			s_ring = new Command[kRingSize];
			s_payload = new u16[kPayloadWords];
		}
		s_writePos.store(0);
		s_readPos.store(0);
		s_payloadWrite = 0;
		s_lastTargetPublished = 0;
		s_pendingIrq.store(0);
		s_pendingCounter.store(0);
		s_shutdown.store(false);
		s_sema.Reset();
		if (!s_thread)
			s_thread = new Threading::Thread();
		s_thread->Start([]() { WorkerLoop(); });
		s_running = true;
		std::fprintf(stderr, "[pcsx2x6] SPU2 mixing on its own thread%s\n", s_syncDebug ? " (PCSX2_SPU2_SYNC: drained after every command)" : "");
	}

	void Stop()
	{
		if (!s_running)
			return;
		Drain();
		s_shutdown.store(true, std::memory_order_release);
		s_sema.NotifyOfWork();
		s_thread->Join();
		s_running = false;
	}

	void ServiceMain()
	{
		if (!s_running)
			return;
		if (const u32 counter = s_pendingCounter.exchange(0, std::memory_order_acquire))
			CounterUpdate(counter);
		if (const u32 irq = s_pendingIrq.exchange(0, std::memory_order_acquire))
		{
			if (irq & 1)
				spu2Irq();
			if (irq & 2)
			{
				if (HW_DMA4_CHCR & 0x01000000)
				{
					HW_DMA4_CHCR &= ~0x01000000;
					psxDmaInterrupt(4);
				}
			}
			if (irq & 4)
			{
				if (HW_DMA7_CHCR & 0x01000000)
				{
					HW_DMA7_CHCR &= ~0x01000000;
					psxDmaInterrupt2(0);
				}
			}
		}
	}

	void Drain()
	{
		if (!s_running)
			return;
		WaitIdle();
		ServiceMain();
	}

	// SPU2async arrives about once per output sample (every ~768 IOP cycles).
	// Publishing a target that often keeps the worker awake for one sample of
	// work at a time and steals a core from the GS driver; batch the targets
	// to kTargetBatch samples unless the caller needs the state now.
	static constexpr u64 kTargetBatchCycles = 768 * 16;

	void PushTarget(u64 cycle, bool force)
	{
		if (!s_running)
			return;
		if (cycle == s_lastTargetPublished)
			return;
		if (!force && cycle - s_lastTargetPublished < kTargetBatchCycles)
			return;
		s_lastTargetPublished = cycle;
		Push({cycle, Cmd::Target, 0, 0, 0});
	}

	void PushWrite(u32 rmem, u16 value, u64 cycle)
	{
		Push({cycle, Cmd::Write, rmem, value, 0});
	}

	void PushDMAWrite(int core, const u16* pMem, u32 size, u64 cycle)
	{
		pxAssert(size < kPayloadWords / 2);
		// Wait until the payload region is free: the worker copies a payload
		// out of the ring when it executes the command, so a region is free
		// once every command that precedes it has been consumed. Keep the
		// producer at most half a ring ahead of the consumer in payload space
		// by draining when the cursor would lap unconsumed commands.
		const u32 off = s_payloadWrite & kPayloadMask;
		const u32 first = std::min(size, kPayloadWords - off);
		std::memcpy(&s_payload[off], pMem, first * sizeof(u16));
		if (first < size)
			std::memcpy(&s_payload[0], pMem + first, (size - first) * sizeof(u16));
		Push({cycle, Cmd::DMAWrite, static_cast<u32>(core), s_payloadWrite, size});
		s_payloadWrite += size;
		// Crude but safe reclaim policy: never let more than half the payload
		// ring be outstanding -- drain if the oldest unconsumed DMA write could
		// still reference the region we are about to overwrite next time.
		static u32 s_lastDrainAt = 0;
		if (s_payloadWrite - s_lastDrainAt > kPayloadWords / 2)
		{
			WaitIdle();
			s_lastDrainAt = s_payloadWrite;
		}
	}

	void PushDMAInterrupt(int core, u64 cycle)
	{
		Push({cycle, Cmd::DMAInterrupt, static_cast<u32>(core), 0, 0});
	}

	void RaiseIrq()
	{
		if (t_onWorker)
			s_pendingIrq.fetch_or(1, std::memory_order_release);
		else
			spu2Irq();
	}

	void RaiseDmaIrq(int core)
	{
		if (t_onWorker)
		{
			// The SPU2 half of spu2DMA4Irq/spu2DMA7Irq runs here, in virtual
			// time; the IOP half (CHCR clear + DMA interrupt) is delivered by
			// ServiceMain on the EE thread.
			if (core == 0)
				SPU2interruptDMA4();
			else
				SPU2interruptDMA7();
			s_pendingIrq.fetch_or(core == 0 ? 2 : 4, std::memory_order_release);
		}
		else if (core == 0)
			spu2DMA4Irq();
		else
			spu2DMA7Irq();
	}

	void RequestCounterUpdate(u32 dmaicounter)
	{
		// Keep the smallest outstanding request: CounterUpdate only ever
		// brings the IOP event closer.
		u32 cur = s_pendingCounter.load(std::memory_order_relaxed);
		while (cur == 0 || dmaicounter < cur)
		{
			if (s_pendingCounter.compare_exchange_weak(cur, dmaicounter, std::memory_order_release, std::memory_order_relaxed))
				break;
		}
	}

} // namespace SPU2Thread
