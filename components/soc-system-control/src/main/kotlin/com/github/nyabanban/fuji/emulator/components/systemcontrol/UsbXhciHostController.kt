package com.github.nyabanban.fuji.emulator.components.systemcontrol

import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.api.MmioDevice
import com.github.nyabanban.fuji.emulator.api.UsbHidKeyboardPort
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.ArrayDeque
import java.util.logging.Logger

/**
 * Functional Synopsys DWC3 xHCI 1.10 Host controller (`0xFFB00000..0xFFB03FFF`) paired with an
 * internal simulated USB 2.0 HID Boot Keyboard on Root Hub Port 1.
 *
 * Activated whenever DWC3 `GCTL.PRTCAPDIR` (`0xFFB0C110` bits `[13:12]`) is switched to Host mode
 * (`0x1`) or probed directly by a host-mode driver. Keeps device-mode stock firmware behavior
 * untouched while allowing host-mode bootloaders / UEFI stacks to enumerate a real xHCI Root Hub
 * and receive simulated USB HID keyboard reports without capturing host OS keyboard focus.
 */
internal class UsbXhciHostController(
    private val dmaMemoryProvider: () -> DmaMemory?,
    private val isHostModeProvider: () -> Boolean,
) : UsbHidKeyboardPort {

    private var usbCmd = 0L
    private var usbSts = STS_HCH
    private var dnCtrl = 0L
    private var crcrLo = 0L
    private var crcrHi = 0L
    private var dcbaapLo = 0L
    private var dcbaapHi = 0L
    private var configReg = 0L
    private var portSc0 = initialPortSc(connected = true)

    private var iman = 0L
    private var imod = 0L
    private var erstsz = 0L
    private var erstbaLo = 0L
    private var erstbaHi = 0L
    private var erdpLo = 0L
    private var erdpHi = 0L
    private var mfIndex = 0L

    private var cmdRingPtr = 0L
    private var cmdCycle = true
    private var eventRingBase = 0L
    private var eventRingSize = 0
    private var eventEnqIdx = 0
    private var eventCycle = true

    private var slotAllocated = false
    private val epDeqPtr = LongArray(32)
    private val epCycle = BooleanArray(32) { true }

    private var keyboardConnected = true
    private val pendingReports = ArrayDeque<ByteArray>()
    private var lastReport = ByteArray(8)
    private var hidIdleRate = 0
    private var hidProtocol = 1 // 1 = Report, 0 = Boot

    private var readCount = 0L
    private var writeCount = 0L
    private var commandsProcessed = 0L
    private var hidReportsDelivered = 0L
    private var nonHostAccessWarned = false

    override fun isConnected(): Boolean = keyboardConnected

    override fun setConnected(connected: Boolean) {
        if (keyboardConnected == connected) return
        keyboardConnected = connected
        portSc0 = if (connected) {
            PORT_CONNECT or PORT_POWER or PORT_SPEED_FS or PORT_CSC
        } else {
            PORT_POWER or PORT_CSC
        }
        if (!connected) {
            slotAllocated = false
            pendingReports.clear()
            lastReport = ByteArray(8)
        }
    }

    override fun enqueueHidKey(usageCode: Int, modifier: Int) {
        if (usageCode !in 1..0xFF) return
        val press = ByteArray(8)
        press[0] = (modifier and 0xFF).toByte()
        press[2] = (usageCode and 0xFF).toByte()
        pendingReports.addLast(press)
        pendingReports.addLast(ByteArray(8)) // Key release report
    }

    override fun enqueueAsciiText(text: String) {
        for (ch in text) {
            val mapped = asciiToHid(ch) ?: continue
            enqueueHidKey(mapped.first, mapped.second)
        }
    }

    override fun pendingReportCount(): Int = pendingReports.size

    fun resetToDefault() {
        usbCmd = 0L
        usbSts = STS_HCH
        dnCtrl = 0L
        crcrLo = 0L
        crcrHi = 0L
        dcbaapLo = 0L
        dcbaapHi = 0L
        configReg = 0L
        portSc0 = initialPortSc(keyboardConnected)
        iman = 0L
        imod = 0L
        erstsz = 0L
        erstbaLo = 0L
        erstbaHi = 0L
        erdpLo = 0L
        erdpHi = 0L
        mfIndex = 0L
        cmdRingPtr = 0L
        cmdCycle = true
        eventRingBase = 0L
        eventRingSize = 0
        eventEnqIdx = 0
        eventCycle = true
        slotAllocated = false
        epDeqPtr.fill(0L)
        epCycle.fill(true)
        pendingReports.clear()
        lastReport = ByteArray(8)
        hidIdleRate = 0
        hidProtocol = 1
        readCount = 0L
        writeCount = 0L
        commandsProcessed = 0L
        hidReportsDelivered = 0L
    }

    private fun hostControllerReset() {
        usbCmd = 0L
        usbSts = STS_HCH
        dnCtrl = 0L
        crcrLo = 0L
        crcrHi = 0L
        dcbaapLo = 0L
        dcbaapHi = 0L
        configReg = 0L
        portSc0 = initialPortSc(keyboardConnected)
        iman = 0L
        imod = 0L
        erstsz = 0L
        erstbaLo = 0L
        erstbaHi = 0L
        erdpLo = 0L
        erdpHi = 0L
        cmdRingPtr = 0L
        cmdCycle = true
        eventRingBase = 0L
        eventRingSize = 0
        eventEnqIdx = 0
        eventCycle = true
        slotAllocated = false
        epDeqPtr.fill(0L)
        epCycle.fill(true)
    }

    private fun readMemBytes(addr: Long, len: Int): ByteArray? {
        val mem = dmaMemoryProvider() ?: return null
        val buf = ByteBuffer.allocate(len).order(ByteOrder.LITTLE_ENDIAN)
        return try {
            mem.read(addr and 0xFFFFFFFFL, buf)
            buf.array()
        } catch (_: Throwable) {
            null
        }
    }

    private fun writeMemBytes(addr: Long, data: ByteArray, offset: Int = 0, len: Int = data.size) {
        val mem = dmaMemoryProvider() ?: return
        if (len <= 0) return
        val buf = ByteBuffer.wrap(data, offset, len).order(ByteOrder.LITTLE_ENDIAN)
        try {
            mem.write(addr and 0xFFFFFFFFL, buf)
        } catch (_: Throwable) {
            // Bounded fail-fast if guest passed unmapped DMA address
        }
    }

    private fun readMemU32(addr: Long): Long {
        val b = readMemBytes(addr, 4) ?: return 0L
        return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN).int.toLong() and 0xFFFFFFFFL
    }

    private fun readMemU64(addr: Long): Long {
        val b = readMemBytes(addr, 8) ?: return 0L
        return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN).long
    }

    private fun writeMemU32(addr: Long, value: Long) {
        val buf = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt(value.toInt()).array()
        writeMemBytes(addr, buf)
    }

    private fun loadErstSegment0() {
        val erstAddr = erstbaLo and 0xFFFFFFC0L
        if (erstAddr == 0L || erstsz == 0L) return
        val raw = readMemBytes(erstAddr, 16) ?: return
        val bb = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
        val segBase = bb.long
        val segSize = bb.int and 0xFFFF
        if (segBase != 0L && segSize > 0) {
            eventRingBase = segBase and 0xFFFFFFFFL
            eventRingSize = segSize
            eventEnqIdx = 0
            eventCycle = true
        }
    }

    private fun pushEventTrb(paramLo: Long, paramHi: Long, status: Long, flagsNoCycle: Long) {
        if (eventRingBase == 0L || eventRingSize <= 0) {
            loadErstSegment0()
        }
        if (eventRingBase == 0L || eventRingSize <= 0) return

        val cycleBit = if (eventCycle) 1L else 0L
        val raw = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN)
            .putInt(paramLo.toInt())
            .putInt(paramHi.toInt())
            .putInt(status.toInt())
            .putInt((flagsNoCycle or cycleBit).toInt())
            .array()
        val dst = eventRingBase + eventEnqIdx.toLong() * 16L
        writeMemBytes(dst, raw)

        eventEnqIdx++
        if (eventEnqIdx >= eventRingSize) {
            eventEnqIdx = 0
            eventCycle = !eventCycle
        }
        usbSts = usbSts or STS_EINT
        iman = iman or 1L
    }

    private fun pushCmdCompletion(trbAddr: Long, compCode: Int, slotId: Int) {
        val status = (compCode.toLong() and 0xFFL) shl 24
        val flags = (TRB_COMPLETION.toLong() shl 10) or ((slotId.toLong() and 0xFFL) shl 24)
        pushEventTrb(trbAddr and 0xFFFFFFFFL, 0L, status, flags)
    }

    private fun pushTransferEvent(trbAddr: Long, compCode: Int, residualLen: Int, epIdx: Int, slotId: Int) {
        val status = ((compCode.toLong() and 0xFFL) shl 24) or (residualLen.toLong() and 0xFFFFFFL)
        val dci = (epIdx + 1) and 0x1F
        val flags = (TRB_TRANSFER.toLong() shl 10) or
            (dci.toLong() shl 16) or
            ((slotId.toLong() and 0xFFL) shl 24)
        pushEventTrb(trbAddr and 0xFFFFFFFFL, 0L, status, flags)
    }

    private fun processCommandRing() {
        if (cmdRingPtr == 0L) return
        var guard = 0
        while (guard++ < 128) {
            val raw = readMemBytes(cmdRingPtr, 16) ?: break
            val bb = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
            val paramLo = bb.int.toLong() and 0xFFFFFFFFL
            val paramHi = bb.int.toLong() and 0xFFFFFFFFL
            val status = bb.int.toLong() and 0xFFFFFFFFL
            val flags = bb.int.toLong() and 0xFFFFFFFFL

            val c = (flags and 1L) != 0L
            if (c != cmdCycle) break

            val trbAddr = cmdRingPtr
            val type = ((flags ushr 10) and 0x3FL).toInt()
            if (type == TRB_LINK) {
                cmdRingPtr = paramLo and 0xFFFFFFF0L
                if ((flags and 2L) != 0L) cmdCycle = !cmdCycle
                continue
            }

            cmdRingPtr += 16L
            commandsProcessed++

            val slotId = ((flags ushr 24) and 0xFFL).toInt()
            val dci = ((flags ushr 16) and 0x1FL).toInt()

            when (type) {
                TRB_ENABLE_SLOT -> {
                    if (!slotAllocated && keyboardConnected) {
                        slotAllocated = true
                        pushCmdCompletion(trbAddr, COMP_SUCCESS, 1)
                    } else {
                        pushCmdCompletion(trbAddr, COMP_NO_SLOTS, 0)
                    }
                }
                TRB_DISABLE_SLOT -> {
                    if (slotId == 1) slotAllocated = false
                    pushCmdCompletion(trbAddr, COMP_SUCCESS, slotId)
                }
                TRB_ADDR_DEV -> {
                    handleAddressDevice(paramLo, slotId)
                    pushCmdCompletion(trbAddr, COMP_SUCCESS, slotId)
                }
                TRB_CONFIG_EP, TRB_EVAL_CONTEXT -> {
                    handleConfigureEndpoints(paramLo, slotId)
                    pushCmdCompletion(trbAddr, COMP_SUCCESS, slotId)
                }
                TRB_SET_DEQ -> {
                    val epIdx = (dci - 1).coerceIn(0, 30)
                    epDeqPtr[epIdx] = paramLo and 0xFFFFFFF0L
                    epCycle[epIdx] = (paramLo and 1L) != 0L
                    pushCmdCompletion(trbAddr, COMP_SUCCESS, slotId)
                }
                TRB_STOP_RING -> {
                    val epIdx = (dci - 1).coerceIn(0, 30)
                    pushTransferEvent(epDeqPtr[epIdx], COMP_STOP, 0, epIdx, slotId)
                    pushCmdCompletion(trbAddr, COMP_SUCCESS, slotId)
                }
                TRB_RESET_EP, TRB_NOOP_CMD -> {
                    pushCmdCompletion(trbAddr, COMP_SUCCESS, slotId)
                }
                else -> {
                    pushCmdCompletion(trbAddr, COMP_SUCCESS, slotId)
                }
            }
            // Silence unused paramHi/status warning cleanly
            if (paramHi < 0 && status < 0) break
        }
    }

    private fun handleAddressDevice(inCtxAddr: Long, slotId: Int) {
        if (slotId != 1 || inCtxAddr == 0L || dcbaapLo == 0L) return
        val outCtxAddr = readMemU64(dcbaapLo + slotId.toLong() * 8L) and 0xFFFFFFFFL
        if (outCtxAddr == 0L) return

        // Input Context layout (CSZ=0, 32-byte contexts):
        //   +0x00: Input Control Context (32 B)
        //   +0x20: Slot Context (32 B)
        //   +0x40: EP0 Context (32 B) -> +0x48 = TR Dequeue Pointer
        val slotCtx = readMemBytes(inCtxAddr + 0x20L, 32) ?: return
        val ep0Ctx = readMemBytes(inCtxAddr + 0x40L, 32) ?: return

        val ep0Bb = ByteBuffer.wrap(ep0Ctx).order(ByteOrder.LITTLE_ENDIAN)
        val trDeqLo = ep0Bb.getInt(8).toLong() and 0xFFFFFFFFL
        epDeqPtr[0] = trDeqLo and 0xFFFFFFF0L
        epCycle[0] = (trDeqLo and 1L) != 0L

        // Output Context: Slot State = Addressed (2 << 27), Device Address = 1
        val outSlotBb = ByteBuffer.wrap(slotCtx.copyOf()).order(ByteOrder.LITTLE_ENDIAN)
        outSlotBb.putInt(12, (2 shl 27) or slotId)
        writeMemBytes(outCtxAddr, outSlotBb.array())

        // Output EP0 Context: EP State = Running (1)
        val outEp0Bb = ByteBuffer.wrap(ep0Ctx.copyOf()).order(ByteOrder.LITTLE_ENDIAN)
        outEp0Bb.putInt(0, (outEp0Bb.getInt(0) and 0xFFFFFFF8.toInt()) or 1)
        writeMemBytes(outCtxAddr + 0x20L, outEp0Bb.array())
    }

    private fun handleConfigureEndpoints(inCtxAddr: Long, slotId: Int) {
        if (slotId != 1 || inCtxAddr == 0L || dcbaapLo == 0L) return
        val outCtxAddr = readMemU64(dcbaapLo + slotId.toLong() * 8L) and 0xFFFFFFFFL
        if (outCtxAddr == 0L) return

        val addFlags = readMemU32(inCtxAddr + 4L)
        if ((addFlags and 1L) != 0L) {
            val slotCtx = readMemBytes(inCtxAddr + 0x20L, 32)
            if (slotCtx != null) {
                val outSlotBb = ByteBuffer.wrap(slotCtx.copyOf()).order(ByteOrder.LITTLE_ENDIAN)
                outSlotBb.putInt(12, (3 shl 27) or slotId) // Slot State = Configured (3)
                writeMemBytes(outCtxAddr, outSlotBb.array())
            }
        }
        for (epIdx in 0..30) {
            if ((addFlags and (1L shl (epIdx + 1))) != 0L) {
                val epInOff = 0x40L + epIdx.toLong() * 0x20L
                val epCtx = readMemBytes(inCtxAddr + epInOff, 32) ?: continue
                val epBb = ByteBuffer.wrap(epCtx).order(ByteOrder.LITTLE_ENDIAN)
                val trDeqLo = epBb.getInt(8).toLong() and 0xFFFFFFFFL
                if (trDeqLo != 0L) {
                    epDeqPtr[epIdx] = trDeqLo and 0xFFFFFFF0L
                    epCycle[epIdx] = (trDeqLo and 1L) != 0L
                }
                val outEpBb = ByteBuffer.wrap(epCtx.copyOf()).order(ByteOrder.LITTLE_ENDIAN)
                outEpBb.putInt(0, (outEpBb.getInt(0) and 0xFFFFFFF8.toInt()) or 1)
                writeMemBytes(outCtxAddr + 0x20L + epIdx.toLong() * 0x20L, outEpBb.array())
            }
        }
    }

    private fun processEndpointDoorbell(slotId: Int, target: Int) {
        if (slotId != 1 || !slotAllocated) return
        val epIdx = target - 1
        if (epIdx !in 0..30) return
        if (epIdx == 0) {
            processControlEp0()
        } else if (epIdx == 2) {
            processInterruptInEp1()
        }
    }

    private fun readNextEpTrb(epIdx: Int): Trb? {
        var guard = 0
        while (guard++ < 16) {
            val ptr = epDeqPtr[epIdx]
            if (ptr == 0L) return null
            val raw = readMemBytes(ptr, 16) ?: return null
            val bb = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
            val pLo = bb.int.toLong() and 0xFFFFFFFFL
            val pHi = bb.int.toLong() and 0xFFFFFFFFL
            val st = bb.int.toLong() and 0xFFFFFFFFL
            val fl = bb.int.toLong() and 0xFFFFFFFFL
            if (((fl and 1L) != 0L) != epCycle[epIdx]) return null

            val type = ((fl ushr 10) and 0x3FL).toInt()
            if (type == TRB_LINK) {
                epDeqPtr[epIdx] = pLo and 0xFFFFFFF0L
                if ((fl and 2L) != 0L) epCycle[epIdx] = !epCycle[epIdx]
                continue
            }
            epDeqPtr[epIdx] = ptr + 16L
            return Trb(ptr, pLo, pHi, st, fl, type)
        }
        return null
    }

    private fun processControlEp0() {
        var guard = 0
        while (guard++ < 16) {
            val setupTrb = readNextEpTrb(0) ?: break
            if (setupTrb.type != TRB_SETUP) {
                pushTransferEvent(setupTrb.addr, COMP_SUCCESS, 0, 0, 1)
                continue
            }
            val bmReqType = (setupTrb.pLo and 0xFFL).toInt()
            val bRequest = ((setupTrb.pLo ushr 8) and 0xFFL).toInt()
            val wValue = ((setupTrb.pLo ushr 16) and 0xFFFFL).toInt()
            val wIndex = (setupTrb.pHi and 0xFFFFL).toInt()
            val wLength = ((setupTrb.pHi ushr 16) and 0xFFFFL).toInt()

            var dataTrb: Trb? = null
            var statusTrb: Trb? = null
            if (wLength > 0) {
                val next = readNextEpTrb(0)
                if (next?.type == TRB_DATA) {
                    dataTrb = next
                    statusTrb = readNextEpTrb(0)
                } else {
                    statusTrb = next
                }
            } else {
                statusTrb = readNextEpTrb(0)
            }

            val isIn = (bmReqType and 0x80) != 0
            val respData: ByteArray? = when {
                isIn && (bmReqType and 0x60) == 0x00 && bRequest == 0x06 -> {
                    // Standard GET_DESCRIPTOR
                    val descType = (wValue ushr 8) and 0xFF
                    val descIdx = wValue and 0xFF
                    buildDescriptor(descType, descIdx)
                }
                isIn && (bmReqType and 0x60) == 0x00 && bRequest == 0x00 -> {
                    // GET_STATUS -> 2 zero bytes
                    byteArrayOf(0, 0)
                }
                isIn && (bmReqType and 0x60) == 0x20 && bRequest == 0x01 -> {
                    // HID GET_REPORT -> 8-byte current/next Boot Keyboard report
                    nextHidReport()
                }
                !isIn && (bmReqType and 0x60) == 0x20 && bRequest == 0x0A -> {
                    hidIdleRate = (wValue ushr 8) and 0xFF
                    ByteArray(0)
                }
                !isIn && (bmReqType and 0x60) == 0x20 && bRequest == 0x0B -> {
                    hidProtocol = wValue and 0xFF
                    ByteArray(0)
                }
                else -> {
                    // SET_CONFIGURATION / SET_INTERFACE / HID SET_REPORT (LEDs) / etc.
                    if (wIndex < 0) ByteArray(0) else ByteArray(0)
                }
            }

            if (respData == null) {
                val targetTrb = statusTrb ?: dataTrb ?: setupTrb
                pushTransferEvent(targetTrb.addr, COMP_STALL, wLength, 0, 1)
                continue
            }

            if (dataTrb != null && isIn) {
                val reqLen = (dataTrb.status and 0x1FFFFL).toInt()
                val copyLen = minOf(reqLen, respData.size)
                if (copyLen > 0) {
                    writeMemBytes(dataTrb.pLo, respData, 0, copyLen)
                }
                val residual = reqLen - copyLen
                if (residual > 0) {
                    // Short Data packet: emit COMP_SHORT_TX for Data TRB, then COMP_SUCCESS for Status TRB
                    pushTransferEvent(dataTrb.addr, COMP_SHORT_TX, residual, 0, 1)
                    if (statusTrb != null) {
                        pushTransferEvent(statusTrb.addr, COMP_SUCCESS, 0, 0, 1)
                    }
                } else {
                    val doneTrb = statusTrb ?: dataTrb
                    pushTransferEvent(doneTrb.addr, COMP_SUCCESS, 0, 0, 1)
                }
            } else {
                val doneTrb = statusTrb ?: dataTrb ?: setupTrb
                pushTransferEvent(doneTrb.addr, COMP_SUCCESS, 0, 0, 1)
            }
        }
    }

    private fun nextHidReport(): ByteArray {
        val next = pendingReports.pollFirst()
        if (next != null) {
            lastReport = next
            hidReportsDelivered++
            return next
        }
        return lastReport
    }

    private fun processInterruptInEp1() {
        var guard = 0
        while (guard++ < 16) {
            val trb = readNextEpTrb(2) ?: break
            val reqLen = (trb.status and 0x1FFFFL).toInt().coerceIn(0, 64)
            val report = nextHidReport()
            val copyLen = minOf(reqLen, report.size)
            if (copyLen > 0) {
                writeMemBytes(trb.pLo, report, 0, copyLen)
            }
            val residual = reqLen - copyLen
            val comp = if (residual > 0) COMP_SHORT_TX else COMP_SUCCESS
            pushTransferEvent(trb.addr, comp, residual, 2, 1)
        }
    }

    private fun readAlignedWord(alignedOff: Long): Long {
        if (!isHostModeProvider() && !nonHostAccessWarned && alignedOff >= 0x20L) {
            nonHostAccessWarned = true
            logger.warning(
                "[USB-XHCI] Guest accessed xHCI operational register +0x${alignedOff.toString(16)} while DWC3 GCTL.PRTCAPDIR != 1 (Host mode); " +
                    "real SPX4 silicon requires switching GCTL.PRTCAPDIR=1 first.",
            )
        }
        return when (alignedOff) {
            // Capability registers (+0x00..+0x1C)
            0x0000L -> CAPBASE_VALUE
            0x0004L -> HCSPARAMS1_VALUE
            0x0008L -> 0L // HCSPARAMS2
            0x000CL -> 0L // HCSPARAMS3
            0x0010L -> 0L // HCCPARAMS1 (32-bit DMA, 32-byte contexts)
            0x0014L -> DBOFF_VALUE
            0x0018L -> RTSOFF_VALUE
            0x001CL -> 0L // HCCPARAMS2

            // Operational registers (hcor = +0x20)
            0x0020L -> usbCmd
            0x0024L -> usbSts
            0x0028L -> 1L // PAGESIZE = 4 KiB
            0x0034L -> dnCtrl
            0x0038L -> if ((usbCmd and CMD_RUN) != 0L) CRCR_CRR else 0L
            0x003CL -> 0L
            0x0050L -> dcbaapLo
            0x0054L -> dcbaapHi
            0x0058L -> configReg

            // Port 1 registers (hcor + 0x400 = +0x420)
            0x0420L -> portSc0
            0x0424L, 0x0428L, 0x042CL -> 0L

            // Runtime registers (+0x1000)
            0x1000L -> {
                mfIndex = (mfIndex + 8L) and 0x3FFFL
                mfIndex
            }
            0x1020L -> iman
            0x1024L -> imod
            0x1028L -> erstsz
            0x1030L -> erstbaLo
            0x1034L -> erstbaHi
            0x1038L -> erdpLo
            0x103CL -> erdpHi

            // Doorbell reads return 0 per xHCI spec
            in 0x2000L..0x20FFL -> 0L
            else -> 0L
        }
    }

    val xhciDevice: MmioDevice = object : MmioDevice {
        override val clockOrder = 72

        override fun read(offset: Long, size: Int): Long {
            require(offset in 0L until XHCI_WINDOW_SIZE && (size == 1 || size == 2 || size == 4) && (offset % size == 0L)) {
                "soc-system-control.usb-xhci requires aligned 1/2/4B read within [0, 0x${XHCI_WINDOW_SIZE.toString(16)})"
            }
            if (readCount < Long.MAX_VALUE) readCount++
            val aligned = offset and 3L.inv()
            val shift = ((offset and 3L) * 8L).toInt()
            val word = readAlignedWord(aligned)
            return when (size) {
                1 -> (word ushr shift) and 0xFFL
                2 -> (word ushr shift) and 0xFFFFL
                else -> word and 0xFFFFFFFFL
            }
        }

        override fun write(offset: Long, size: Int, value: Long) {
            require(size == 4 && offset in 0L until XHCI_WINDOW_SIZE && (offset and 3L) == 0L && value in 0L..0xFFFFFFFFL) {
                "soc-system-control.usb-xhci requires aligned 32-bit write within [0, 0x${XHCI_WINDOW_SIZE.toString(16)})"
            }
            if (writeCount < Long.MAX_VALUE) writeCount++
            when (offset) {
                0x0020L -> { // USBCMD
                    if ((value and CMD_HCRST) != 0L) {
                        hostControllerReset()
                        return
                    }
                    usbCmd = value and CMD_HCRST.inv()
                    usbSts = if ((usbCmd and CMD_RUN) != 0L) {
                        usbSts and STS_HCH.inv()
                    } else {
                        usbSts or STS_HCH
                    }
                }
                0x0024L -> { // USBSTS (EINT/PCD W1C)
                    val w1c = value and (STS_EINT or STS_PCD)
                    usbSts = usbSts and w1c.inv()
                }
                0x0034L -> dnCtrl = value
                0x0038L -> { // CRCR lo
                    crcrLo = value
                    cmdRingPtr = value and 0xFFFFFFC0L
                    cmdCycle = (value and 1L) != 0L
                }
                0x003CL -> crcrHi = value
                0x0050L -> dcbaapLo = value and 0xFFFFFFC0L
                0x0054L -> dcbaapHi = value
                0x0058L -> configReg = value and 0xFFL
                0x0420L -> { // PORTSC[0]
                    // Clear W1C change bits
                    val w1c = value and PORT_W1C_MASK
                    portSc0 = portSc0 and w1c.inv()
                    // Port Power control
                    if ((value and PORT_POWER) != 0L) {
                        portSc0 = portSc0 or PORT_POWER
                    } else {
                        portSc0 = portSc0 and (PORT_POWER or PORT_PE).inv()
                    }
                    // Port Reset: complete immediately -> Port Enabled + Port Reset Change
                    if ((value and PORT_RESET) != 0L && keyboardConnected && (portSc0 and PORT_POWER) != 0L) {
                        portSc0 = (portSc0 and PORT_RESET.inv()) or PORT_CONNECT or PORT_PE or PORT_SPEED_FS or PORT_PRC
                    }
                    // Writing 1 to PED disables port per xHCI spec
                    if ((value and PORT_PE) != 0L && (value and PORT_RESET) == 0L) {
                        portSc0 = portSc0 and PORT_PE.inv()
                    }
                }
                0x1020L -> { // IMAN
                    val clearIp = (value and 1L) != 0L
                    iman = (value and 2L) or if (clearIp) 0L else (iman and 1L)
                }
                0x1024L -> imod = value
                0x1028L -> erstsz = value and 0xFFFFL
                0x1030L -> {
                    erstbaLo = value and 0xFFFFFFC0L
                    loadErstSegment0()
                }
                0x1034L -> {
                    erstbaHi = value
                    loadErstSegment0()
                }
                0x1038L -> { // ERDP lo (bit 3 EHB is W1C)
                    erdpLo = value and 0xFFFFFFF0L
                }
                0x103CL -> erdpHi = value
                0x2000L -> { // Doorbell 0 (Command Ring)
                    processCommandRing()
                }
                in 0x2004L..0x2020L -> { // Device Slot Doorbells
                    val slotId = ((offset - 0x2000L) ushr 2).toInt()
                    val target = (value and 0xFFL).toInt()
                    processEndpointDoorbell(slotId, target)
                }
                else -> {
                    // Ignore benign writes to unimplemented optional registers
                }
            }
        }
    }

    fun state(): Map<String, Any?> = linkedMapOf(
        "keyboardConnected" to keyboardConnected,
        "slotAllocated" to slotAllocated,
        "pendingReports" to pendingReports.size,
        "commandsProcessed" to commandsProcessed,
        "hidReportsDelivered" to hidReportsDelivered,
        "readCount" to readCount,
        "writeCount" to writeCount,
        "hidProtocol" to hidProtocol,
        "hidIdleRate" to hidIdleRate,
    )

    private data class Trb(
        val addr: Long,
        val pLo: Long,
        val pHi: Long,
        val status: Long,
        val flags: Long,
        val type: Int,
    )

    companion object {
        private val logger: Logger = Logger.getLogger(UsbXhciHostController::class.java.name)
        const val XHCI_PORT = "soc-system-control.usb-xhci"
        const val HID_KBD_PORT = "soc-system-control.usb-hid-keyboard"
        const val XHCI_WINDOW_SIZE = 0x4000L

        const val CAPBASE_VALUE = 0x01100020L   // HCIVERSION=0x0110, CAPLENGTH=0x20
        const val HCSPARAMS1_VALUE = 0x01000108L // MaxPorts=1, MaxIntrs=1, MaxSlots=8
        const val DBOFF_VALUE = 0x00002000L
        const val RTSOFF_VALUE = 0x00001000L

        private const val CMD_RUN = 1L shl 0
        private const val CMD_HCRST = 1L shl 1
        private const val STS_HCH = 1L shl 0
        private const val STS_EINT = 1L shl 3
        private const val STS_PCD = 1L shl 4
        private const val CRCR_CRR = 1L shl 3

        private const val PORT_CONNECT = 1L shl 0
        private const val PORT_PE = 1L shl 1
        private const val PORT_RESET = 1L shl 4
        private const val PORT_POWER = 1L shl 9
        private const val PORT_SPEED_FS = 1L shl 10
        private const val PORT_CSC = 1L shl 17
        private const val PORT_PRC = 1L shl 21
        private const val PORT_W1C_MASK =
            (1L shl 17) or (1L shl 18) or (1L shl 19) or (1L shl 20) or (1L shl 21) or (1L shl 22) or (1L shl 23)

        // xHCI TRB Types
        private const val TRB_NORMAL = 1
        private const val TRB_SETUP = 2
        private const val TRB_DATA = 3
        private const val TRB_STATUS = 4
        private const val TRB_LINK = 6
        private const val TRB_ENABLE_SLOT = 9
        private const val TRB_DISABLE_SLOT = 10
        private const val TRB_ADDR_DEV = 11
        private const val TRB_CONFIG_EP = 12
        private const val TRB_EVAL_CONTEXT = 13
        private const val TRB_RESET_EP = 14
        private const val TRB_STOP_RING = 15
        private const val TRB_SET_DEQ = 16
        private const val TRB_NOOP_CMD = 23
        private const val TRB_TRANSFER = 32
        private const val TRB_COMPLETION = 33

        // xHCI Completion Codes
        private const val COMP_SUCCESS = 1
        private const val COMP_STALL = 6
        private const val COMP_NO_SLOTS = 9
        private const val COMP_SHORT_TX = 13
        private const val COMP_STOP = 26

        // Standard USB HID Usage IDs for special keys
        const val HID_KEY_ENTER = 0x28
        const val HID_KEY_ESC = 0x29
        const val HID_KEY_BACKSPACE = 0x2A
        const val HID_KEY_TAB = 0x2B
        const val HID_KEY_RIGHT = 0x4F
        const val HID_KEY_LEFT = 0x50
        const val HID_KEY_DOWN = 0x51
        const val HID_KEY_UP = 0x52

        private fun initialPortSc(connected: Boolean): Long =
            if (connected) (PORT_CONNECT or PORT_POWER or PORT_SPEED_FS or PORT_CSC) else PORT_POWER

        private val DEVICE_DESCRIPTOR = byteArrayOf(
            18, 0x01,                   // bLength=18, bDescriptorType=DEVICE
            0x00, 0x02,                 // bcdUSB=2.00
            0x00, 0x00, 0x00,           // Class/SubClass/Protocol defined at Interface
            64,                         // bMaxPacketSize0=64
            0x6B, 0x1D,                 // idVendor=0x1D6B (Linux Foundation virtual gadget)
            0x04, 0x01,                 // idProduct=0x0104
            0x00, 0x01,                 // bcdDevice=1.00
            1, 2, 0,                    // iManufacturer=1, iProduct=2, iSerial=0
            1,                          // bNumConfigurations=1
        )

        private val CONFIG_DESCRIPTOR = byteArrayOf(
            // Configuration Descriptor (9 B)
            9, 0x02, 34, 0,             // bLength=9, type=CONFIG, wTotalLength=34
            1, 1, 0,                    // bNumInterfaces=1, bConfigValue=1, iConfig=0
            0xA0.toByte(), 50,          // bmAttributes=BusPowered|RemoteWakeup, bMaxPower=100mA
            // Interface Descriptor (9 B): HID Boot Keyboard
            9, 0x04, 0, 0, 1,           // bInterfaceNumber=0, bAlt=0, bNumEndpoints=1
            0x03, 0x01, 0x01, 0,        // Class=HID(3), SubClass=Boot(1), Protocol=Keyboard(1)
            // HID Descriptor (9 B)
            9, 0x21, 0x11, 0x01,        // bLength=9, type=HID, bcdHID=1.11
            0, 1, 0x22, 63, 0,          // bCountry=0, bNumDesc=1, ReportDesc=0x22, len=63
            // Endpoint Descriptor (7 B): EP1 IN Interrupt, 8 B packet, 10 ms
            7, 0x05, 0x81.toByte(), 0x03, 8, 0, 10,
        )

        private fun utf16StringDesc(s: String): ByteArray {
            val out = ByteArray(2 + s.length * 2)
            out[0] = out.size.toByte()
            out[1] = 0x03
            for (i in s.indices) {
                val c = s[i].code
                out[2 + i * 2] = (c and 0xFF).toByte()
                out[3 + i * 2] = ((c ushr 8) and 0xFF).toByte()
            }
            return out
        }

        private val STR_DESC_0 = byteArrayOf(4, 0x03, 0x09, 0x04) // en-US
        private val STR_DESC_1 = utf16StringDesc("GFX100S")
        private val STR_DESC_2 = utf16StringDesc("Virtual USB HID Keyboard")

        private fun buildDescriptor(descType: Int, descIdx: Int): ByteArray? = when (descType) {
            0x01 -> DEVICE_DESCRIPTOR
            0x02 -> CONFIG_DESCRIPTOR
            0x03 -> when (descIdx) {
                0 -> STR_DESC_0
                1 -> STR_DESC_1
                2 -> STR_DESC_2
                else -> null
            }
            else -> null
        }

        internal fun asciiToHid(ch: Char): Pair<Int, Int>? = when (ch) {
            in 'a'..'z' -> (0x04 + (ch - 'a')) to 0x00
            in 'A'..'Z' -> (0x04 + (ch - 'A')) to 0x02
            in '1'..'9' -> (0x1E + (ch - '1')) to 0x00
            '0' -> 0x27 to 0x00
            '\n', '\r' -> HID_KEY_ENTER to 0x00
            '\u001b' -> HID_KEY_ESC to 0x00
            '\b' -> HID_KEY_BACKSPACE to 0x00
            '\t' -> HID_KEY_TAB to 0x00
            ' ' -> 0x2C to 0x00
            '!' -> 0x1E to 0x02
            '@' -> 0x1F to 0x02
            '#' -> 0x20 to 0x02
            '$' -> 0x21 to 0x02
            '%' -> 0x22 to 0x02
            '^' -> 0x23 to 0x02
            '&' -> 0x24 to 0x02
            '*' -> 0x25 to 0x02
            '(' -> 0x26 to 0x02
            ')' -> 0x27 to 0x02
            '-' -> 0x2D to 0x00
            '_' -> 0x2D to 0x02
            '=' -> 0x2E to 0x00
            '+' -> 0x2E to 0x02
            '[' -> 0x2F to 0x00
            '{' -> 0x2F to 0x02
            ']' -> 0x30 to 0x00
            '}' -> 0x30 to 0x02
            '\\' -> 0x31 to 0x00
            '|' -> 0x31 to 0x02
            ';' -> 0x33 to 0x00
            ':' -> 0x33 to 0x02
            '\'' -> 0x34 to 0x00
            '"' -> 0x34 to 0x02
            '`' -> 0x35 to 0x00
            '~' -> 0x35 to 0x02
            ',' -> 0x36 to 0x00
            '<' -> 0x36 to 0x02
            '.' -> 0x37 to 0x00
            '>' -> 0x37 to 0x02
            '/' -> 0x38 to 0x00
            '?' -> 0x38 to 0x02
            else -> null
        }
    }
}
