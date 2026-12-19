// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "Gif_Unit.h"
#include "VUmicro.h"
#include "Vif_Dma.h"
#include "Vif_Dynarec.h"
#include "Vif_Unpack.h"

//------------------------------------------------------------------
// VifCode Transfer Interpreter (Vif0/Vif1)
//------------------------------------------------------------------

// A code that has to wait asks for a stall: FLUSH until VU1 and the GIF paths are idle, MSCAL until the
// microprogram before it has ended, DIRECT until PATH2 can take its data. The stall is the DMA channel's
// (VifStallEnable is the channel's STR bit). Data written to the FIFO register has no channel behind it:
// nothing sets vifstalled, the handler returns 0 again, and vifTransferLoop called it for ever, the EE
// thread inside it (PCSX2: "vif stall code not implemented"). Marvel Nemesis writes a FLUSH to the VIF1
// FIFO when a fight loads.
//
// The console keeps the word in the FIFO and lets the EE go on. There is no FIFO to keep it in here, so
// the wait is given what it waits for, now: VU1 runs to the end of its microprogram, the GIF unit hands
// over the packets it holds. A FLUSH that still waits is taken as done: what it guards, the order of the
// packets, is the GIF unit's business in the emulator. Any other code gives up the rest of the write.
// Returns whether the loop goes on.
_vifT static bool vifWaitWithoutDma(u32* &data) {
	vifStruct& vifX = GetVifX;
	u32& pSize = vifX.vifpacketsize;
	const u32 cmd = vifX.cmd & 0x7f;

	if (idx)
	{
		if (vifX.waitforvu)
		{
			vu1Finish(true);
			if (!(VU0.VI[REG_VPU_STAT].UL & 0x500))
			{
				vifX.waitforvu = false;
				vif1Regs.stat.VEW = false;
			}
		}
		if (vif1Regs.stat.VGW && gifUnit.CanDoGif())
			gifUnit.Execute(false, true);
	}
	else if (vifX.waitforvu)
	{
		vu0Finish();
		if (!(VU0.VI[REG_VPU_STAT].UL & 0x5))
		{
			vifX.waitforvu = false;
			vif0Regs.stat.VEW = false;
		}
	}

	int ret = vifCmdHandler[idx][cmd](vifX.pass, data);
	const bool flush = cmd == 0x10 || cmd == 0x11 || cmd == 0x13; // FLUSHE, FLUSH, FLUSHA
	bool done = false;
	if (ret == 0 && !vifX.vifstalled.enabled && flush)
	{
		vifX.waitforvu = false;
		vifXRegs.stat.VEW = false;
		if (idx)
			vif1Regs.stat.VGW = false;
		vifX.cmd = 0;
		vifX.pass = 0;
		ret = 1;
		done = true;
	}

	static bool s_said = false;
	if (!s_said)
	{
		s_said = true;
		Console.Warning("VIF%d: code %02x written to the FIFO has to wait, with no DMA to stall: %s", idx, cmd,
			done ? "taken as done" : (ret ? "the wait was served" : "the rest of the write is dropped"));
	}

	data  += ret;
	pSize -= ret;
	return ret != 0;
}

// VIF1's loop, with the transfer's position held in locals. The generic loop reaches the data pointer through
// a reference and the size through vif1, and the call through the handler table makes the compiler store and
// reload both on every command. Here they are written back only where something else reads them: before a
// handler or vifExecQueue runs, and at the end. The register-setting commands and NOP are done in the loop
// itself, exactly as their handlers' first pass does them, and an UNPACK takes its data in the same step as its
// setup when the transfer holds more words, as the next trip round the loop would have.
static void vif1TransferLoop(u32*& data_ref)
{
	vifStruct& vifX = vif1;
	VIFregisters& regs = vif1Regs;
	u32* data = data_ref;
	u32 n = vifX.vifpacketsize;

	regs.stat.VPS |= VPS_TRANSFERRING;
	regs.stat.ER1 = false;
	while (n > 0 && !vifX.vifstalled.enabled)
	{
		if (!vifX.cmd)
		{
			const u32 code = data[0];
			if (!regs.err.MII)
			{
				if (vifX.irq && !CHECK_VIF1STALLHACK)
					break;
				vifX.irq |= code >> 31;
			}
			regs.code = code;
			const u32 c = (code >> 24) & 0x7f;
			if (IsDevBuild && TraceLogging.EE.VIFcode.IsActive())
			{
				vifX.cmd = code >> 24;
				vifX.vifpacketsize = n;
				vifCmdHandler[1][c](2, data);
				vifX.cmd = 0;
			}
			switch (c)
			{
				case 0x00: // NOP
					vifX.vifpacketsize = n;
					vifExecQueue(1);
					if (n > 1 && ((data[1] >> 24) & 0x7f) == 0x6 && (data[1] & 0x1)) // MSKPATH3 next
					{
						vifX.vifstalled.enabled = VifStallEnable(vif1ch);
						vifX.vifstalled.value = VIF_TIMING_BREAK;
					}
					data++;
					n--;
					continue;
				case 0x01: // STCYCL
					regs.cycle.cl = static_cast<u8>(code);
					regs.cycle.wl = static_cast<u8>(code >> 8);
					data++;
					n--;
					continue;
				case 0x02: // OFFSET
					regs.stat.DBF = false;
					regs.ofst = code & 0x3ff;
					regs.tops = regs.base;
					data++;
					n--;
					continue;
				case 0x03: // BASE
					regs.base = code & 0x3ff;
					data++;
					n--;
					continue;
				case 0x04: // ITOP
					regs.itops = code & 0x3ff;
					data++;
					n--;
					continue;
				case 0x05: // STMOD
					regs.mode = code & 0x3;
					data++;
					n--;
					continue;
				default:
					break;
			}
			vifX.cmd = code >> 24;
			if ((c & 0x60) == 0x60 && c != 0x67 && c != 0x77 && c != 0x7b) // UNPACK
			{
				vifX.vifpacketsize = n;
				vifUnpackSetup<1>(data);
				data++;
				n--;
				if (n == 0 || vifX.vifstalled.enabled)
					continue;
				vifX.vifpacketsize = n;
				const int ret = nVifUnpack<1>(reinterpret_cast<const u8*>(data));
				data += ret;
				n -= ret;
				continue;
			}
		}

		vifX.vifpacketsize = n;
		const int ret = vifCmdHandler[1][vifX.cmd & 0x7f](vifX.pass, data);
		data += ret;
		n -= ret;
		// As in the generic loop: a code that waits with no DMA channel to stall keeps its cmd.
		if (ret == 0 && vifX.cmd && !vifX.vifstalled.enabled) [[unlikely]]
		{
			vifX.vifpacketsize = n;
			const bool go_on = vifWaitWithoutDma<1>(data);
			n = vifX.vifpacketsize;
			if (!go_on)
				break;
		}
		if (vifX.vifstalled.enabled && !vif1ch.chcr.STR)
			DevCon.Warning("Warning! VIF1 stalled during FIFO transfer!");
	}
	vifX.vifpacketsize = n;
	data_ref = data;
}

// Interprets packet
_vifT void vifTransferLoop(u32* &data) {
	if constexpr (idx == 1)
	{
		vif1TransferLoop(data);
		return;
	}
	vifStruct& vifX = GetVifX;

	u32& pSize = vifX.vifpacketsize;

	int ret = 0;

	vifXRegs.stat.VPS |= VPS_TRANSFERRING;
	vifXRegs.stat.ER1  = false;
	//VIF_LOG("Starting VIF%d loop, pSize = %x, stalled = %x", idx, pSize, vifX.vifstalled.enabled );
	while (pSize > 0 && !vifX.vifstalled.enabled) {

		if(!vifX.cmd) { // Get new VifCode

			if(!vifXRegs.err.MII)
			{
				if(vifX.irq && !CHECK_VIF1STALLHACK)
					break;

				vifX.irq      |= data[0] >> 31;
			}

			vifXRegs.code = data[0];
			vifX.cmd	  = data[0] >> 24;


			VIF_LOG("New VifCMD %x tagsize %x irq %d", vifX.cmd, vifX.tag.size, vifX.irq);
			if (IsDevBuild && TraceLogging.EE.VIFcode.IsActive()) {
				// Pass 2 means "log it"
				vifCmdHandler[idx][vifX.cmd & 0x7f](2, data);
			}
		}

		ret = vifCmdHandler[idx][vifX.cmd & 0x7f](vifX.pass, data);
		data   += ret;
		pSize  -= ret;
		// A code that waits keeps its cmd, to be run again. A code that ended with no word taken (an
		// UNPACK of no data) has cleared it: the loop goes on to the next code by itself.
		if (ret == 0 && vifX.cmd && !vifX.vifstalled.enabled) [[unlikely]]
		{
			if (!vifWaitWithoutDma<idx>(data))
				break;
		}
		if (vifX.vifstalled.enabled)
		{
			int current_STR = idx ? vif1ch.chcr.STR : vif0ch.chcr.STR;
			if (!current_STR)
				DevCon.Warning("Warning! VIF%d stalled during FIFO transfer!", idx);
		}
	}
}

_vifT static __fi bool vifTransfer(u32 *data, int size, bool TTE) {
	vifStruct& vifX = GetVifX;

	// irqoffset necessary to add up the right qws, or else will spin (spiderman)
	int transferred = vifX.irqoffset.enabled ? vifX.irqoffset.value : 0;

	vifX.vifpacketsize = size;
	vifTransferLoop<idx>(data);

	transferred += size - vifX.vifpacketsize;

	//Make this a minimum of 1 cycle so if it's the end of the packet it doesnt just fall through.
	//Metal Saga can do this, just to be safe :)
	if (!idx) g_vif0Cycles += std::max(1, (int)((transferred * BIAS) >> 2));
	else	  g_vif1Cycles += std::max(1, (int)((transferred * BIAS) >> 2));

	vifX.irqoffset.value = transferred % 4; // cannot lose the offset

	if (vifX.irq && vifX.cmd == 0) {
		VIF_LOG("Vif%d IRQ Triggering", idx);
		//Always needs to be set to return to the correct offset if there is data left.
		vifX.vifstalled.enabled = VifStallEnable(vifXch);
		vifX.vifstalled.value = VIF_IRQ_STALL;
	}

	if (!TTE) // *WARNING* - Tags CAN have interrupts! so lets just ignore the dma modifying stuffs (GT4)
	{
		transferred  = transferred >> 2;
		transferred = std::min((int)vifXch.qwc, transferred);
		vifXch.madr +=(transferred << 4);
		vifXch.qwc  -= transferred;

		hwDmacSrcTadrInc(vifXch);

		vifX.irqoffset.enabled = false;

		if(!vifXch.qwc)
			vifX.inprogress &= ~0x1;
		else if (vifX.irqoffset.value != 0)
			vifX.irqoffset.enabled = true;
	}
	else
	{
		if(vifX.irqoffset.value != 0){
			vifX.irqoffset.enabled = true;
		}else
			vifX.irqoffset.enabled = false;
	}

	vifExecQueue(idx);

	return !vifX.vifstalled.enabled;
}

// When TTE is set to 1, MADR and QWC are not updated as part of the transfer.
bool VIF0transfer(u32 *data, int size, bool TTE) {
	return vifTransfer<0>(data, size, TTE);
}
bool VIF1transfer(u32 *data, int size, bool TTE) {
	return vifTransfer<1>(data, size, TTE);
}
