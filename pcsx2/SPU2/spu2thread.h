// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+
//
// SPU2 mixing worker (SPU2/Output ThreadedMixing, off by default; GameDB speedHacks spu2Thread).
//
// The whole SPU2 timeline -- voice mixing, reverb, DMA state machine, SPU
// memory -- moves to one worker thread. The IOP side (EE thread) no longer
// touches that state directly: every register write, DMA write and DMA
// completion is queued with the IOP cycle at which it happened, and the
// worker replays it at that virtual time between mixing ticks, so the
// audio is produced exactly as the single-threaded code would. State reads
// (register reads, DMA reads, savestates) first drain the queue and wait
// for the worker to go idle, then read the quiescent state in place.
//
// What the worker must hand back to the IOP (SPU2 IRQ, the DMA-progress
// counter re-arm, DMA completion) is posted as flags and delivered from
// the EE thread at the next SPU2async, i.e. within one IOP event slot plus
// the worker's lag. That latency is the one behaviour this option changes.
#pragma once

#include "common/Pcsx2Defs.h"

namespace SPU2Thread
{
	bool Enabled();
	bool OnWorker(); // true when called from the worker thread

	void Start(); // SPU2::Open, after InternalReset, and when the setting changes
	void Stop();  // SPU2::Close, and when the setting changes

	// Wait for every queued command to be executed and the worker to be idle.
	// Also delivers the pending IOP-side callbacks.
	void Drain();

	// EE-thread producers.
	void PushTarget(u64 cycle, bool force = false);            // mix up to `cycle` (batched unless forced)
	void PushWrite(u32 rmem, u16 value, u64 cycle);            // SPU2write
	void PushDMAWrite(int core, const u16* pMem, u32 size, u64 cycle); // copies pMem
	void PushDMAInterrupt(int core, u64 cycle);                // SPU2interruptDMA4/7

	// Delivers pending IRQ / counter / DMA-completion callbacks on the EE
	// thread. Called from SPU2async and Drain.
	void ServiceMain();

	// Virtual IOP cycle the SPU2 code should use instead of psxRegs.cycle:
	// the command's cycle on the worker, the live clock on the EE thread.
	u64 Now();

	// Worker-side hooks (no-ops that fall through to the direct call when the
	// worker is not the caller).
	void RaiseIrq();             // instead of spu2Irq()
	void RaiseDmaIrq(int core);  // instead of spu2DMA4Irq()/spu2DMA7Irq()
	void RequestCounterUpdate(u32 dmaicounter); // instead of CounterUpdate's psxCounters re-arm

	// While a DMA read is in flight the IOP expects the SPU2 to fill its
	// memory in virtual time: run synchronously until it completes.
	bool ForceSynchronous();
} // namespace SPU2Thread
