package com.github.nyabanban.fuji.emulator.runtime

import com.github.nyabanban.fuji.emulator.api.AsyncPipelineFences
import com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.api.Exposure
import com.github.nyabanban.fuji.emulator.api.Imx461ExposurePort
import com.github.nyabanban.fuji.emulator.api.LensParameters
import com.github.nyabanban.fuji.emulator.api.MmioMirrorHandle
import com.github.nyabanban.fuji.emulator.api.MmioMirrorSlotSpec
import com.github.nyabanban.fuji.emulator.api.MmioMirrorWindowSpec
import com.github.nyabanban.fuji.emulator.api.NativeMmioMirrorPort
import com.github.nyabanban.fuji.emulator.api.SensorPort
import org.slf4j.LoggerFactory
import java.lang.foreign.Arena
import java.lang.foreign.FunctionDescriptor
import java.lang.foreign.Linker
import java.lang.foreign.MemorySegment
import java.lang.foreign.SymbolLookup
import java.lang.foreign.ValueLayout
import java.lang.invoke.MethodHandle
import java.lang.invoke.MethodHandles
import java.lang.invoke.VarHandle
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Arrays
import kotlin.math.roundToInt

/**
 * Explicit behavioral discovery support for the 0xFFF7E000 primary image resizer bank (`RESZ`)
 * (DAT section4.bin 011FCC68..011FDAF8, caller/ISR 0128F434..01290490, channel 9 -> GIC IRQ 132):
 * - 0xFFF7E000..0xFFF7E118 (71 aligned 32-bit words, no holes)
 *
 * Behavioral rules (HYPOTHESIS):
 * - 0xFFF7E000: 011FCCD4..011FCCF8 writes 0 and polls bit 0 == 1 until reset completes; reads assert bit 0.
 * - 0xFFF7E10C: 011FCC70..011FCCD0 clears 0xFFF7E100 bit 28 and 0xFFF7E104 bits 31:28, then polls
 *   0xFFF7E10C == 0x01000100; reads assert bit 8 (0x100) when 0xFFF7E100 bit 28 is clear and bit 24
 *   (0x01000000) when 0xFFF7E104 bits 31:28 are clear.
 * - Under `fff7e000-irq132-completion-v1`: writing 0xFFF7E004 bit 0 after address/stride setup performs
 *   packed UYVY422 bilinear DMA scaling (`E0C0/E0C4` -> `E0D4/E0D8`) and asserts GIC level IRQ 132
 *   after 64 ticks; cleared by writing bit 0 to 0xFFF7E10C.
 * - All other DAT-verified offsets retain written 32-bit words (initially 0).
 */
internal class ImageScalerE000 private constructor(
    private val registerValues: LongArray,
    val profile: String = PROFILE,
    private var pendingCompletionTick: Long? = null,
    private var irqAsserted: Boolean = false,
    private var e014Written: Boolean = false,
    private var scaleCount: Long = 0L,
) : NativeMmioMirrorPort {
    constructor(profile: String = PROFILE) : this(LongArray(REGISTER_ADDRESSES.size), profile) {
        require(profile in PROFILES) { "Unknown $KEY selection: $profile" }
    }

    private val mirrors = arrayOfNulls<MmioMirrorHandle>(MIRROR_WINDOW_COUNT)

    private fun pullDirtyWindow(winIdx: Int) {
        val h = mirrors[winIdx] ?: return
        var rem = h.consumeDirtyMask()
        if (rem == 0L) return
        if (winIdx == 0 && (rem and (1L shl E014_SLOT)) != 0L) {
            e014Written = true
        }
        val baseSlot = winIdx shl 6
        while (rem != 0L) {
            val local = java.lang.Long.numberOfTrailingZeros(rem)
            rem = rem and (rem - 1L)
            val slot = baseSlot + local
            if (slot in registerValues.indices) {
                registerValues[slot] = h.readSlot(local).toLong() and 0xFFFF_FFFFL
            }
        }
    }

    private fun pullDirtyMirrors() {
        pullDirtyWindow(0)
        pullDirtyWindow(1)
    }

    private fun syncStatusSlots() {
        mirrors[0]?.let { h0 ->
            h0.writeSlotRaw(0, observableWord(0xfff7e000L, 0).toInt())
            h0.writeSlotRaw(E004_SLOT, registerValues[E004_SLOT].toInt())
        }
        mirrors[1]?.let { h1 ->
            h1.writeSlotRaw(E100_SLOT and 63, registerValues[E100_SLOT].toInt())
            h1.writeSlotRaw(E104_SLOT and 63, registerValues[E104_SLOT].toInt())
            h1.writeSlotRaw(E10C_SLOT and 63, observableWord(0xfff7e10cL, E10C_SLOT).toInt())
        }
    }

    private fun syncWindowMirror(winIdx: Int) {
        val h = mirrors[winIdx] ?: return
        h.consumeDirtyMask()
        val baseSlot = winIdx shl 6
        val count = minOf(64, REGISTER_ADDRESSES.size - baseSlot)
        for (local in 0 until count) {
            val slot = baseSlot + local
            h.writeSlotRaw(local, observableWord(REGISTER_ADDRESSES[slot], slot).toInt())
        }
        if (h.hasRwControl) {
            h.setWritableMask(if (winIdx == 0) WIN0_WRITABLE_MASK else WIN1_WRITABLE_MASK)
        }
        h.setValidMask(h.allSlotsMask)
    }

    override fun describeMmioMirrorWindows(): List<MmioMirrorWindowSpec> = listOf(
        MmioMirrorWindowSpec(
            portName = "${MIRROR_PORT_PREFIX}0",
            windowSize = 0x100L,
            slots = List(64) { i -> MmioMirrorSlotSpec(i * 4L, 4) },
            addressOffset = 0L,
            writableMask = WIN0_WRITABLE_MASK,
        ),
        MmioMirrorWindowSpec(
            portName = "${MIRROR_PORT_PREFIX}1",
            windowSize = (SIZE - 0x100).toLong(),
            slots = List(REGISTER_ADDRESSES.size - 64) { i -> MmioMirrorSlotSpec(i * 4L, 4) },
            addressOffset = 0x100L,
            writableMask = WIN1_WRITABLE_MASK,
        ),
    )

    override fun attachMmioMirror(portName: String, handle: MmioMirrorHandle) {
        if (!portName.startsWith(MIRROR_PORT_PREFIX)) return
        val w = portName.substring(MIRROR_PORT_PREFIX.length).toIntOrNull() ?: return
        if (w in mirrors.indices) {
            mirrors[w] = handle
            syncWindowMirror(w)
        }
    }

    override fun detachMmioMirrors() {
        pullDirtyMirrors()
        for (w in mirrors.indices) {
            mirrors[w]?.invalidateAll()
            mirrors[w] = null
        }
    }

    fun nextDeadline(): Long? = if (profile == IRQ132_PROFILE) pendingCompletionTick else null
    fun nextDeadlinePrimitive(): Long = if (profile == IRQ132_PROFILE) (pendingCompletionTick ?: Long.MAX_VALUE) else Long.MAX_VALUE

    private fun applyWrite(
        address: Long,
        slot: Int,
        value: Long,
        tick: Long,
        onAckIrq132: (() -> Unit)?,
    ) {
        if (profile == IRQ132_PROFILE) {
            when {
                address == 0xfff7e000L && value == 0L -> {
                    pendingCompletionTick = null
                    if (irqAsserted) {
                        irqAsserted = false
                        onAckIrq132?.invoke()
                    }
                    registerValues[E004_SLOT] = registerValues[E004_SLOT] and 1L.inv()
                    e014Written = false
                    registerValues[slot] = value
                }
                address == 0xfff7e10cL -> {
                    if ((value and 1L) != 0L && irqAsserted) {
                        irqAsserted = false
                        onAckIrq132?.invoke()
                    }
                    registerValues[slot] = value and 1L.inv()
                }
                address == 0xfff7e004L -> {
                    registerValues[slot] = value
                    if ((value and 1L) != 0L) {
                        pullDirtyMirrors()
                        if (registerValues[E0C4_SLOT] != 0L || registerValues[E0D8_SLOT] != 0L || registerValues[E0EC_SLOT] != 0L) {
                            pendingCompletionTick = tick + COMPLETION_DELAY_TICKS
                        }
                    }
                }
                address == 0xfff7e014L -> {
                    e014Written = true
                    registerValues[slot] = value
                }
                else -> registerValues[slot] = value
            }
        } else {
            when {
                address == 0xfff7e000L && value == 0L -> {
                    registerValues[E004_SLOT] = registerValues[E004_SLOT] and 1L.inv()
                    e014Written = false
                    registerValues[slot] = value
                }
                address == 0xfff7e014L -> {
                    e014Written = true
                    registerValues[slot] = value
                }
                else -> registerValues[slot] = value
            }
        }
        if (address == 0xfff7e000L || address == 0xfff7e004L || address == 0xfff7e100L ||
            address == 0xfff7e104L || address == 0xfff7e10cL
        ) {
            syncStatusSlots()
        } else {
            mirrors[slot ushr 6]?.writeSlotRaw(slot and 63, registerValues[slot].toInt())
        }
    }

    /** Allocation-free 32-bit aligned access fast path for overflowing relaxed-mode discovery journals. */
    fun accessFast(
        address: Long,
        write: Boolean,
        value: Long,
        tick: Long,
        onAckIrq132: () -> Unit,
    ): Long {
        val slot = ((address - BASE) ushr 2).toInt()
        pullDirtyWindow(slot ushr 6)
        if (!write) return observableWord(address, slot)
        applyWrite(address, slot, value, tick, onAckIrq132)
        return value
    }

    fun access(
        address: Long,
        write: Boolean,
        value: Long,
        tick: Long = 0L,
        onAckIrq132: (() -> Unit)? = null,
    ): Triple<Long, Long, Long>? {
        val rel = address - BASE
        if (rel < 0L || rel >= SIZE.toLong() || (rel and 3L) != 0L) return null
        val slot = (rel ushr 2).toInt()
        pullDirtyMirrors()
        val prior = observableWord(address, slot)
        if (write) {
            applyWrite(address, slot, value, tick, onAckIrq132)
            val next = observableWord(address, slot)
            return Triple(value, prior, next)
        }
        return Triple(prior, prior, prior)
    }

    private var rawSensorScratch: ByteArray? = null
    private var warnedNominalExposureFallback: Boolean = false

    fun beforeInstruction(
        tick: Long,
        dmaMemory: DmaMemory? = null,
        sensor: SensorPort? = null,
        lens: LensParameters? = null,
        exposurePort: Imx461ExposurePort? = null,
        asyncAllowed: Boolean = false,
        assertIrq132: () -> Unit,
    ) {
        if (profile != IRQ132_PROFILE) return
        val due = pendingCompletionTick ?: return
        if (tick < due) return
        pendingCompletionTick = null
        pullDirtyMirrors()
        performPixelDma(tick, dmaMemory, sensor, lens, exposurePort, asyncAllowed)
        scaleCount++
        irqAsserted = true
        registerValues[E004_SLOT] = registerValues[E004_SLOT] and 1L.inv()
        syncStatusSlots()
        assertIrq132()
    }

    private fun performPixelDma(
        tick: Long,
        dmaMemory: DmaMemory?,
        sensor: SensorPort?,
        lens: LensParameters?,
        exposurePort: Imx461ExposurePort? = null,
        asyncAllowed: Boolean = false,
    ) {
        val srcAddr = ((registerValues[E0C0_SLOT] and 3L) shl 32) or (registerValues[E0C4_SLOT] and 0xffffffffL)
        val dstAddr = ((registerValues[E0D4_SLOT] and 3L) shl 32) or (registerValues[E0D8_SLOT] and 0xffffffffL)
        val srcStrideBytes = (registerValues[E0D0_SLOT] and 0x3ffffL).toInt()
        val dstStrideBytes = (registerValues[E0E4_SLOT] and 0x3ffffL).toInt()
        if (srcAddr == 0L || dstAddr == 0L || srcStrideBytes == 0 || dstStrideBytes == 0) return

        val memory = requireNotNull(dmaMemory) { "RESZ pixel DMA requires DmaMemory" }
        val e008 = registerValues[E008_SLOT]
        val srcFmt = (e008 and 0x3L).toInt()
        val dstFmt = ((e008 ushr 4) and 0x3L).toInt()

        val srcW = ((registerValues[E00C_SLOT] and 0x3fffL) + 1L).toInt()
        val srcH = (((registerValues[E00C_SLOT] ushr 16) and 0x3fffL) + 1L).toInt()
        val cropX = (registerValues[E010_SLOT] and 0x3fffL).toInt()
        val cropY = ((registerValues[E010_SLOT] ushr 16) and 0x3fffL).toInt()
        val hDecim = ((registerValues[E01C_SLOT] ushr 16) and 7L).toInt().coerceAtMost(3)
        val vDecim = ((registerValues[E020_SLOT] ushr 16) and 7L).toInt().coerceAtMost(3)
        val cropWDecim = ((registerValues[E014_SLOT] and 0x3fffL) + 1L).toInt()
        val cropHDecim = (((registerValues[E014_SLOT] ushr 16) and 0x3fffL) + 1L).toInt()
        val useE014Crop = e014Written || registerValues[E014_SLOT] != 0L
        val cropW = if (useE014Crop) minOf(srcW - cropX, cropWDecim shl hDecim) else (srcW - cropX)
        val cropH = if (useE014Crop) minOf(srcH - cropY, cropHDecim shl vDecim) else (srcH - cropY)
        val dstW = ((registerValues[E018_SLOT] and 0x3fffL) + 1L).toInt()
        val dstH = (((registerValues[E018_SLOT] ushr 16) and 0x3fffL) + 1L).toInt()

        require(cropX in 0 until srcW && cropY in 0 until srcH && cropW >= 1 && cropH >= 1) {
            "Invalid RESZ crop ($cropX,$cropY,${cropW}x$cropH) for ${srcW}x$srcH"
        }
        val srcUvAddr = ((registerValues[E0C8_SLOT] and 3L) shl 32) or (registerValues[E0CC_SLOT] and 0xffffffffL)
        val dstUvAddr = ((registerValues[E0DC_SLOT] and 3L) shl 32) or (registerValues[E0E0_SLOT] and 0xffffffffL)
        val effSrcFmt = when (srcFmt) {
            FMT_Y0L2 -> FMT_Y0L2
            FMT_NV12 -> FMT_NV12
            1 -> if (srcUvAddr != 0L) FMT_NV12 else FMT_YYUV422
            else -> FMT_YYUV422
        }
        val effDstFmt = when (dstFmt) {
            FMT_Y0L2 -> FMT_Y0L2
            FMT_NV12 -> FMT_NV12
            1 -> if (dstUvAddr != 0L) FMT_NV12 else FMT_YYUV422
            else -> FMT_YYUV422
        }
        if (effSrcFmt == FMT_Y0L2 && effDstFmt == FMT_Y0L2) {
            scaleMovieTiles(memory, srcAddr, srcStrideBytes, cropX, cropY, cropW, cropH,
                dstAddr, dstStrideBytes, dstW, dstH, asyncAllowed)
            return
        }
        if (effSrcFmt == FMT_Y0L2 && effDstFmt == FMT_YYUV422) {
            AsyncPipelineFences.awaitIsp()
            AsyncPipelineFences.awaitScaler()
            readMovieTiles(memory, srcAddr, srcStrideBytes, cropX, cropY, cropW, cropH,
                dstAddr, dstStrideBytes, dstW, dstH)
            return
        }
        if (effSrcFmt == FMT_YYUV422 && effDstFmt == FMT_Y0L2) {
            writeMovieTiles(memory, srcAddr, srcStrideBytes, cropX, cropY, cropW, cropH,
                dstAddr, dstStrideBytes, dstW, dstH, asyncAllowed)
            return
        }
        if (effSrcFmt == FMT_NV12 || effDstFmt == FMT_NV12) {
            AsyncPipelineFences.awaitIsp()
            AsyncPipelineFences.awaitScaler()
            performNv12OrCrossFormatDma(
                memory = memory,
                effSrcFmt = effSrcFmt,
                effDstFmt = effDstFmt,
                srcAddr = srcAddr,
                srcUvAddr = srcUvAddr,
                srcStrideBytes = srcStrideBytes,
                srcW = srcW,
                srcH = srcH,
                cropX = cropX,
                cropY = cropY,
                cropW = cropW,
                cropH = cropH,
                dstAddr = dstAddr,
                dstUvAddr = dstUvAddr,
                dstStrideBytes = dstStrideBytes,
                dstW = dstW,
                dstH = dstH,
            )
            return
        }
        AsyncPipelineFences.awaitIsp()
        AsyncPipelineFences.awaitScaler()
        val maxStridePixels = srcStrideBytes / 2
        require(srcStrideBytes >= 2 && cropX < maxStridePixels && dstStrideBytes >= dstW * 2) {
            "RESZ stride too small: srcStride=$srcStrideBytes dstStride=$dstStrideBytes"
        }
        val effectiveCropW = minOf(cropW, maxStridePixels - cropX)
        val maxSrcX = cropX + effectiveCropW - 1
        val maxSrcY = cropY + cropH - 1
        val lastRowBytes = minOf(srcStrideBytes.toLong(), ((maxSrcX + 2) and 1.inv()).toLong() * 2L)
        val srcSpan = ((cropY + cropH - 1).toLong() * srcStrideBytes) + lastRowBytes
        val dstSpan = ((dstH - 1).toLong() * dstStrideBytes) + dstW.toLong() * 2L
        require(srcSpan in 1L..MAX_PIXEL_DMA_BYTES && dstSpan in 1L..MAX_PIXEL_DMA_BYTES) {
            "RESZ DMA span out of bounds: srcSpan=$srcSpan dstSpan=$dstSpan max=$MAX_PIXEL_DMA_BYTES"
        }
        require(srcAddr in 1L..(0x4_0000_0000L - srcSpan) && dstAddr in 1L..(0x4_0000_0000L - dstSpan)) {
            "RESZ DMA address out of 34-bit physical range: " +
                "srcAddr=0x${srcAddr.toString(16)}(e0c0=0x${registerValues[E0C0_SLOT].toString(16)},e0c4=0x${registerValues[E0C4_SLOT].toString(16)},span=0x${srcSpan.toString(16)}) " +
                "dstAddr=0x${dstAddr.toString(16)}(e0d4=0x${registerValues[E0D4_SLOT].toString(16)},e0d8=0x${registerValues[E0D8_SLOT].toString(16)},span=0x${dstSpan.toString(16)}) " +
                "e0e8=0x${registerValues[E0EC_SLOT - 1].toString(16)} e0ec=0x${registerValues[E0EC_SLOT].toString(16)} " +
                "src=${srcW}x${srcH}(stride=$srcStrideBytes) crop=($cropX,$cropY,${cropW}x$cropH) dst=${dstW}x${dstH}(stride=$dstStrideBytes) e008=0x${e008.toString(16)}"
        }

        val highTransfer = srcAddr + srcSpan > 0x1_0000_0000L || dstAddr + dstSpan > 0x1_0000_0000L
        fun checkPhysicalBuffers() {
            memory.check(srcAddr, srcSpan, false)
            memory.check(dstAddr, dstSpan, true)
        }
        val packedUyvy = effSrcFmt == FMT_YYUV422 && effDstFmt == FMT_YYUV422
        if (highTransfer && (!packedUyvy || runCatching { checkPhysicalBuffers() }.isFailure)) {
            if (srcAddr >= 0x1_0000_0000L && dstAddr < 0x1_0000_0000L && effDstFmt == FMT_YYUV422 && sensor != null) {
                synthesizeHighAxiSourceToUyvyDst(
                    tick = tick,
                    memory = memory,
                    sensor = sensor,
                    lens = lens,
                    exposurePort = exposurePort,
                    hwSrcW = srcW,
                    hwSrcH = srcH,
                    hwCropX = cropX,
                    hwCropY = cropY,
                    hwCropW = cropW,
                    hwCropH = cropH,
                    dstAddr = dstAddr,
                    dstW = dstW,
                    dstH = dstH,
                    dstStrideBytes = dstStrideBytes,
                )
            }
            return
        }
        if (!highTransfer) {
            checkPhysicalBuffers()
        }

        val stepX = 1 shl hDecim
        val stepY = 1 shl vDecim
        val directRam = memory as? DirectGuestRamPort
        val disjoint = srcAddr + srcSpan <= dstAddr || dstAddr + dstSpan <= srcAddr
        if (cropX == 0 && cropY == 0 && effectiveCropW == dstW && cropH == dstH &&
            stepX == 1 && stepY == 1 && srcStrideBytes == dstStrideBytes && srcSpan == dstSpan
        ) {
            if (disjoint && directRam != null) {
                val directSrc = directRam.sliceDirect(srcAddr, srcSpan, write = false)
                val directDst = directRam.sliceDirect(dstAddr, dstSpan, write = true)
                if (directSrc != null && directDst != null) {
                    java.lang.foreign.MemorySegment.copy(directSrc, 0L, directDst, 0L, srcSpan)
                    directRam.notifyDirectWrite(dstAddr, dstSpan)
                    return
                }
            }
            val transferBuf = ByteArray(minOf(DMA_CHUNK_BYTES, srcSpan.toInt()))
            var done = 0L
            while (done < srcSpan) {
                val chunk = minOf(transferBuf.size.toLong(), srcSpan - done).toInt()
                val readSlice = ByteBuffer.wrap(transferBuf, 0, chunk)
                memory.read(srcAddr + done, readSlice)
                require(readSlice.remaining() == 0) { "Incomplete RESZ source DMA read" }
                val writeSlice = ByteBuffer.wrap(transferBuf, 0, chunk)
                memory.write(dstAddr + done, writeSlice)
                require(writeSlice.remaining() == 0) { "Incomplete RESZ destination DMA write" }
                done += chunk.toLong()
            }
            return
        }

        fun sourceColumns() = IntArray(dstW) { x ->
            if (dstW == 1) cropX else cropX + (x.toLong() * (effectiveCropW - 1) / (dstW - 1)).toInt()
        }
        fun sourceY(y: Int) = if (dstH == 1) cropY else cropY + (y.toLong() * (cropH - 1) / (dstH - 1)).toInt()

        // Two 102 MP stills can be queued at once. Stream disjoint large surfaces by row so
        // 102 MP still thumbnails/crops never allocate a 204 MiB full-source JVM ByteArray;
        // overlapping crops below retain the source before writing the first destination row.
        val largeDst = dstW.toLong() * dstH > FAST_SCALE_PIXEL_THRESHOLD
        val largeSource = srcSpan > FAST_SCALE_SRC_BYTES && stepX == 1 && stepY == 1
        val large = largeDst || largeSource
        // Native C11 AVX2/MT fast path directly over DirectGuestRamPort (zero 204 MiB copy,
        // inline non-mutating Milbeaut black-margin word normalization, bit-exact match to Kotlin).
        val directDst = directRam?.sliceDirect(dstAddr, dstSpan, write = true)
        if (disjoint && directRam != null && directDst != null && NativeRuntimeSimdBridge.isScaleYyuv422Available) {
            val directSrc = directRam.sliceDirect(srcAddr, srcSpan, write = false)
            if (directSrc != null &&
                NativeRuntimeSimdBridge.scaleYyuv422Direct(
                    src = directSrc,
                    srcLen = srcSpan,
                    dst = directDst,
                    srcStride = srcStrideBytes,
                    dstStride = dstStrideBytes,
                    cropX = cropX,
                    cropY = cropY,
                    cropW = cropW,
                    cropH = cropH,
                    effectiveCropW = effectiveCropW,
                    dstW = dstW,
                    dstH = dstH,
                    stepX = stepX,
                    stepY = stepY,
                    nearestMode = large,
                )
            ) {
                directRam.notifyDirectWrite(dstAddr, dstSpan)
                return
            }
            // High-AXI / cross-window large source -> direct low-RAM destination: stream strips of
            // needed source rows and scale directly into directDst in native C11 (zero Dynarmic.writeMemory).
            if (directSrc == null && large) {
                val rowLen = lastRowBytes.toInt()
                val stripHeight = minOf(64, dstH)
                val stripBytes = rowLen * stripHeight
                if (stripBytes in 1..(16 * 1024 * 1024)) {
                    val stripBuf = if (highSrcStripScratch.size >= stripBytes) highSrcStripScratch
                    else ByteArray(stripBytes).also { highSrcStripScratch = it }
                    val stripSeg = java.lang.foreign.MemorySegment.ofArray(stripBuf)
                    var dyStart = 0
                    var allOk = true
                    while (dyStart < dstH) {
                        val rowsInStrip = minOf(stripHeight, dstH - dyStart)
                        var prevSy = -1
                        var prevRowOff = -1
                        for (i in 0 until rowsInStrip) {
                            val sy = sourceY(dyStart + i)
                            val dstRowOff = i * rowLen
                            if (sy == prevSy && prevRowOff >= 0) {
                                System.arraycopy(stripBuf, prevRowOff, stripBuf, dstRowOff, rowLen)
                            } else {
                                val readSlice = ByteBuffer.wrap(stripBuf, dstRowOff, rowLen)
                                memory.read(srcAddr + sy.toLong() * srcStrideBytes, readSlice)
                                check(!readSlice.hasRemaining()) { "Incomplete RESZ source row" }
                                prevSy = sy
                                prevRowOff = dstRowOff
                            }
                        }
                        val dstSliceOff = dyStart.toLong() * dstStrideBytes
                        val dstSliceLen = (rowsInStrip - 1).toLong() * dstStrideBytes + dstW.toLong() * 2L
                        val ok = NativeRuntimeSimdBridge.scaleYyuv422Direct(
                            src = stripSeg,
                            srcLen = rowsInStrip.toLong() * rowLen.toLong(),
                            dst = directDst.asSlice(dstSliceOff, dstSliceLen),
                            srcStride = rowLen,
                            dstStride = dstStrideBytes,
                            cropX = cropX,
                            cropY = 0,
                            cropW = cropW,
                            cropH = rowsInStrip,
                            effectiveCropW = effectiveCropW,
                            dstW = dstW,
                            dstH = rowsInStrip,
                            stepX = 1,
                            stepY = 1,
                            nearestMode = true,
                        )
                        if (!ok) {
                            allOk = false
                            break
                        }
                        dyStart += rowsInStrip
                    }
                    if (allOk) {
                        directRam.notifyDirectWrite(dstAddr, dstSpan)
                        return
                    }
                }
            }
        }
        // Overlapping src/dst or non-direct src -> snapshot src once and scale directly into directDst via C11.
        if (directRam != null && directDst != null && NativeRuntimeSimdBridge.isScaleYyuv422Available &&
            (!disjoint || !large) && srcSpan <= FAST_SCALE_SRC_BYTES
        ) {
            val srcLenInt = srcSpan.toInt()
            val srcBuf = if (overlapSrcScratch.size >= srcLenInt) overlapSrcScratch
            else ByteArray(srcLenInt).also { overlapSrcScratch = it }
            val directSrc = directRam.sliceDirect(srcAddr, srcSpan, write = false)
            if (directSrc != null) {
                java.lang.foreign.MemorySegment.copy(directSrc, java.lang.foreign.ValueLayout.JAVA_BYTE, 0L, srcBuf, 0, srcLenInt)
            } else {
                var readDone = 0
                while (readDone < srcLenInt) {
                    val chunk = minOf(DMA_CHUNK_BYTES, srcLenInt - readDone)
                    val slice = ByteBuffer.wrap(srcBuf, readDone, chunk)
                    memory.read(srcAddr + readDone.toLong(), slice)
                    require(slice.remaining() == 0) { "Incomplete RESZ source DMA read" }
                    readDone += chunk
                }
            }
            if (NativeRuntimeSimdBridge.scaleYyuv422Direct(
                    src = java.lang.foreign.MemorySegment.ofArray(srcBuf),
                    srcLen = srcSpan,
                    dst = directDst,
                    srcStride = srcStrideBytes,
                    dstStride = dstStrideBytes,
                    cropX = cropX,
                    cropY = cropY,
                    cropW = cropW,
                    cropH = cropH,
                    effectiveCropW = effectiveCropW,
                    dstW = dstW,
                    dstH = dstH,
                    stepX = stepX,
                    stepY = stepY,
                    nearestMode = large,
                )
            ) {
                directRam.notifyDirectWrite(dstAddr, dstSpan)
                return
            }
        }
        if (large && disjoint && (highTransfer || largeSource)) {
            val sourceRow = ByteArray(lastRowBytes.toInt())
            val outputRow = ByteArray(dstW * 2)
            val input = ByteBuffer.wrap(sourceRow)
            val output = ByteBuffer.wrap(outputRow)
            val xMap = sourceColumns()
            var previousY = -1
            for (dy in 0 until dstH) {
                val sy = sourceY(dy)
                if (sy != previousY) {
                    input.clear()
                    memory.read(srcAddr + sy.toLong() * srcStrideBytes, input)
                    check(!input.hasRemaining()) { "Incomplete RESZ source row" }
                    normalizeMilbeautBlackMarginWords(sourceRow)
                    if (effectiveCropW == dstW && cropX % 2 == 0) {
                        sourceRow.copyInto(outputRow, 0, cropX * 2, (cropX + dstW) * 2)
                    } else {
                        scaleNearestUyvyRow(sourceRow, 0, xMap, outputRow, 0)
                    }
                    previousY = sy
                }
                output.clear()
                memory.write(dstAddr + dy.toLong() * dstStrideBytes, output)
                check(!output.hasRemaining()) { "Incomplete RESZ destination row" }
            }
            return
        }
        val src = ByteArray(srcSpan.toInt())
        var readDone = 0
        while (readDone < src.size) {
            val chunk = minOf(DMA_CHUNK_BYTES, src.size - readDone)
            val slice = ByteBuffer.wrap(src, readDone, chunk)
            memory.read(srcAddr + readDone.toLong(), slice)
            require(slice.remaining() == 0) { "Incomplete RESZ source DMA read" }
            readDone += chunk
        }
        normalizeMilbeautBlackMarginWords(src)
        val rowBytes = dstW * 2
        if (large) {
            val dstFull = ByteArray(dstSpan.toInt())
            val xMap = sourceColumns()
            for (dy in 0 until dstH) {
                val srcRowOff = sourceY(dy) * srcStrideBytes
                scaleNearestUyvyRow(src, srcRowOff, xMap, dstFull, dy * dstStrideBytes)
            }
            var writeDone = 0
            while (writeDone < dstFull.size) {
                val chunk = minOf(DMA_CHUNK_BYTES, dstFull.size - writeDone)
                val slice = ByteBuffer.wrap(dstFull, writeDone, chunk)
                memory.write(dstAddr + writeDone.toLong(), slice)
                require(slice.remaining() == 0) { "Incomplete RESZ destination DMA write" }
                writeDone += chunk
            }
            return
        }
        val rowBuf = ByteArray(rowBytes)
        val dstFullBuf = if (dstStrideBytes == rowBytes) ByteArray(dstSpan.toInt()) else null

        fun sampleY(bx: Int, by: Int): Int {
            if (stepX == 1 && stepY == 1) {
                val off = by * srcStrideBytes + (bx and 1.inv()) * 2 + (bx and 1)
                return if (off < src.size) src[off].toInt() and 0xff else 0
            }
            val xEnd = minOf(bx + stepX, cropX + cropW)
            val yEnd = minOf(by + stepY, cropY + cropH)
            var sum = 0
            var count = 0
            for (yy in by until yEnd) {
                val rowOff = yy * srcStrideBytes
                for (xx in bx until xEnd) {
                    val off = rowOff + (xx and 1.inv()) * 2 + (xx and 1)
                    if (off < src.size) sum += src[off].toInt() and 0xff
                    count++
                }
            }
            return if (count == 0) 0 else sum / count
        }

        fun sampleU(bx: Int, by: Int): Int {
            if (stepX == 1 && stepY == 1) {
                val colOff = (bx and 1.inv()) * 2 + 2
                val off = by * srcStrideBytes + colOff
                return if (colOff < srcStrideBytes && off < src.size) src[off].toInt() and 0xff else 128
            }
            val xEnd = minOf(bx + stepX, cropX + cropW)
            val yEnd = minOf(by + stepY, cropY + cropH)
            var sum = 0
            var count = 0
            for (yy in by until yEnd) {
                val rowOff = yy * srcStrideBytes
                for (xx in bx until xEnd) {
                    val colOff = (xx and 1.inv()) * 2 + 2
                    val off = rowOff + colOff
                    sum += if (colOff < srcStrideBytes && off < src.size) src[off].toInt() and 0xff else 128
                    count++
                }
            }
            return if (count == 0) 128 else sum / count
        }

        fun sampleV(bx: Int, by: Int): Int {
            if (stepX == 1 && stepY == 1) {
                val colOff = (bx and 1.inv()) * 2 + 3
                val off = by * srcStrideBytes + colOff
                return if (colOff < srcStrideBytes && off < src.size) src[off].toInt() and 0xff else 128
            }
            val xEnd = minOf(bx + stepX, cropX + cropW)
            val yEnd = minOf(by + stepY, cropY + cropH)
            var sum = 0
            var count = 0
            for (yy in by until yEnd) {
                val rowOff = yy * srcStrideBytes
                for (xx in bx until xEnd) {
                    val colOff = (xx and 1.inv()) * 2 + 3
                    val off = rowOff + colOff
                    sum += if (colOff < srcStrideBytes && off < src.size) src[off].toInt() and 0xff else 128
                    count++
                }
            }
            return if (count == 0) 128 else sum / count
        }

        fun bilinear(c00: Int, c10: Int, c01: Int, c11: Int, fx: Double, fy: Double): Int {
            val top = c00 + (c10 - c00) * fx
            val bot = c01 + (c11 - c01) * fx
            return (top + (bot - top) * fy + 0.5).toInt().coerceIn(0, 255)
        }

        for (dy in 0 until dstH) {
            val sy = if (dstH == 1) cropY.toDouble() else cropY + (dy.toDouble() * (cropH - 1)) / (dstH - 1)
            val y0 = sy.toInt().coerceIn(cropY, maxSrcY)
            val y1 = (y0 + stepY).coerceIn(cropY, maxSrcY)
            val fy = ((sy - y0) / stepY).coerceIn(0.0, 1.0)

            var dx = 0
            while (dx < dstW) {
                val sx0 = if (dstW == 1) cropX.toDouble() else cropX + (dx.toDouble() * (cropW - 1)) / (dstW - 1)
                val x0a = sx0.toInt().coerceIn(cropX, maxSrcX)
                val x0b = (x0a + stepX).coerceIn(cropX, maxSrcX)
                val fx0 = ((sx0 - x0a) / stepX).coerceIn(0.0, 1.0)

                val outY0 = bilinear(sampleY(x0a, y0), sampleY(x0b, y0), sampleY(x0a, y1), sampleY(x0b, y1), fx0, fy)
                val outU0 = bilinear(sampleU(x0a, y0), sampleU(x0b, y0), sampleU(x0a, y1), sampleU(x0b, y1), fx0, fy)
                val outV0 = bilinear(sampleV(x0a, y0), sampleV(x0b, y0), sampleV(x0a, y1), sampleV(x0b, y1), fx0, fy)

                val p = dx * 2
                if (dx + 1 < dstW) {
                    val sx1 = if (dstW == 1) cropX.toDouble() else cropX + ((dx + 1).toDouble() * (cropW - 1)) / (dstW - 1)
                    val x1a = sx1.toInt().coerceIn(cropX, maxSrcX)
                    val x1b = (x1a + stepX).coerceIn(cropX, maxSrcX)
                    val fx1 = ((sx1 - x1a) / stepX).coerceIn(0.0, 1.0)

                    val outY1 = bilinear(sampleY(x1a, y0), sampleY(x1b, y0), sampleY(x1a, y1), sampleY(x1b, y1), fx1, fy)
                    val outU1 = bilinear(sampleU(x1a, y0), sampleU(x1b, y0), sampleU(x1a, y1), sampleU(x1b, y1), fx1, fy)
                    val outV1 = bilinear(sampleV(x1a, y0), sampleV(x1b, y0), sampleV(x1a, y1), sampleV(x1b, y1), fx1, fy)

                    rowBuf[p] = outY0.toByte()
                    rowBuf[p + 1] = outY1.toByte()
                    rowBuf[p + 2] = ((outU0 + outU1) / 2).coerceIn(0, 255).toByte()
                    rowBuf[p + 3] = ((outV0 + outV1) / 2).coerceIn(0, 255).toByte()
                } else {
                    rowBuf[p] = outY0.toByte()
                    rowBuf[p + 1] = outY0.toByte()
                }
                dx += 2
            }
            if (dstFullBuf != null) {
                System.arraycopy(rowBuf, 0, dstFullBuf, dy * rowBytes, rowBytes)
            } else {
                memory.write(dstAddr + dy.toLong() * dstStrideBytes, ByteBuffer.wrap(rowBuf))
            }
        }
        if (dstFullBuf != null) {
            var writeDone = 0
            while (writeDone < dstFullBuf.size) {
                val chunk = minOf(DMA_CHUNK_BYTES, dstFullBuf.size - writeDone)
                val slice = ByteBuffer.wrap(dstFullBuf, writeDone, chunk)
                memory.write(dstAddr + writeDone.toLong(), slice)
                require(slice.remaining() == 0) { "Incomplete RESZ destination DMA write" }
                writeDone += chunk
            }
        }
    }

    private fun scaleNearestUyvyRow(
        src: ByteArray, srcRowOff: Int, sxMap: IntArray, output: ByteArray, dstRowOff: Int,
    ) {
        val dstW = sxMap.size
        var dx = 0
        while (dx < dstW) {
            val x0 = sxMap[dx]
            val pair0 = srcRowOff + (x0 and 1.inv()) * 2
            val y0Off = pair0 + (x0 and 1)
            val y0 = if (y0Off < src.size) src[y0Off] else 0
            val uOff = pair0 + 2
            val u0 = if (uOff < src.size) src[uOff] else 128.toByte()
            val p = dstRowOff + dx * 2
            if (dx + 1 < dstW) {
                val x1 = sxMap[dx + 1]
                val pair1 = srcRowOff + (x1 and 1.inv()) * 2
                val vOff = pair0 + 3
                val v0 = if (vOff < src.size) src[vOff] else 128.toByte()
                val y1Off = pair1 + (x1 and 1)
                val y1 = if (y1Off < src.size) src[y1Off] else 0
                output[p] = y0
                output[p + 1] = y1
                output[p + 2] = u0
                output[p + 3] = v0
            } else {
                output[p] = y0
                output[p + 1] = y0
            }
            dx += 2
        }
    }

    private var movieSource = ByteArray(0)
    private var movieTileRow = ByteArray(0)
    private var highSrcStripScratch = ByteArray(0)
    private var overlapSrcScratch = ByteArray(0)
    private var movieTileCacheKey = Long.MIN_VALUE
    private var movieTileX0Off = IntArray(0)
    private var movieTileX1Off = IntArray(0)
    private var movieTileChromaOff = IntArray(0)

    private var playbackUyvy = ByteArray(0)

    /**
     * Real-silicon UniResz0 NV12 (`fmt=2`) and cross-format (`NV12 <-> NV12`, `Y0L2 -> NV12`,
     * `NV12 -> YYUV422`, `YYUV422 -> NV12`, `NV12 -> Y0L2`) DMA resampler.
     * Uses our hand-written x86-64 AVX2 ASM kernels (`fuji_isp_scale_nv12_mt` &
     * `fuji_isp_y0l2_to_nv12_mt`) when available, with a bit-exact pure-Kotlin scalar fallback.
     */
    private fun performNv12OrCrossFormatDma(
        memory: DmaMemory,
        effSrcFmt: Int,
        effDstFmt: Int,
        srcAddr: Long,
        srcUvAddr: Long,
        srcStrideBytes: Int,
        srcW: Int,
        srcH: Int,
        cropX: Int,
        cropY: Int,
        cropW: Int,
        cropH: Int,
        dstAddr: Long,
        dstUvAddr: Long,
        dstStrideBytes: Int,
        dstW: Int,
        dstH: Int,
    ) {
        val effSrcUvAddr = if (srcUvAddr != 0L) srcUvAddr else srcAddr + srcH.toLong() * srcStrideBytes
        val effDstUvAddr = if (dstUvAddr != 0L) dstUvAddr else dstAddr + dstH.toLong() * dstStrideBytes

        // Fast zero-copy direct-RAM paths for NV12 -> NV12 and 1:1 Y0L2 -> NV12
        val direct = memory as? DirectGuestRamPort
        if (effSrcFmt == FMT_NV12 && effDstFmt == FMT_NV12) {
            require(srcStrideBytes >= cropX + cropW && dstStrideBytes >= dstW) {
                "Invalid NV12 stride: srcStride=$srcStrideBytes dstStride=$dstStrideBytes"
            }
            val srcUvH = (cropH + 1) ushr 1
            val dstUvH = (dstH + 1) ushr 1
            val srcYBase = srcAddr + cropY.toLong() * srcStrideBytes + cropX.toLong()
            val srcUvBase = effSrcUvAddr + (cropY ushr 1).toLong() * srcStrideBytes + (cropX and 1.inv()).toLong()
            val srcYSpan = (cropH - 1L) * srcStrideBytes + cropW
            val srcUvSpan = (srcUvH - 1L) * srcStrideBytes + ((cropW + 1) and 1.inv())
            val dstYSpan = (dstH - 1L) * dstStrideBytes + dstW
            val dstUvSpan = (dstUvH - 1L) * dstStrideBytes + ((dstW + 1) and 1.inv())
            memory.check(srcYBase, srcYSpan, false)
            memory.check(srcUvBase, srcUvSpan, false)
            memory.check(dstAddr, dstYSpan, true)
            memory.check(effDstUvAddr, dstUvSpan, true)
            if (direct != null && Avx2NativeScaler.isAvailable) {
                val sY = direct.sliceDirect(srcYBase, srcYSpan, write = false)
                val sUv = direct.sliceDirect(srcUvBase, srcUvSpan, write = false)
                val dY = direct.sliceDirect(dstAddr, dstYSpan, write = true)
                val dUv = direct.sliceDirect(effDstUvAddr, dstUvSpan, write = true)
                if (sY != null && sUv != null && dY != null && dUv != null &&
                    Avx2NativeScaler.scaleNv12Direct(
                        sY, sUv, cropW, cropH, srcStrideBytes, srcStrideBytes,
                        dY, dUv, dstW, dstH, dstStrideBytes, dstStrideBytes,
                    )
                ) {
                    direct.notifyDirectWrite(dstAddr, dstYSpan)
                    direct.notifyDirectWrite(effDstUvAddr, dstUvSpan)
                    return
                }
            }
            val srcY = readDmaBytes(memory, srcYBase, srcYSpan.toInt())
            val srcUv = readDmaBytes(memory, srcUvBase, srcUvSpan.toInt())
            val dstY = ByteArray(dstYSpan.toInt())
            val dstUv = ByteArray(dstUvSpan.toInt())
            scaleNv12Buffers(
                srcY, srcUv, cropW, cropH, srcStrideBytes, srcStrideBytes,
                dstY, dstUv, dstW, dstH, dstStrideBytes, dstStrideBytes,
            )
            writeDmaBytes(memory, dstAddr, dstY)
            writeDmaBytes(memory, effDstUvAddr, dstUv)
            return
        }

        // Fast 1:1 Y0L2 -> NV12 unpack directly via AVX2 ASM
        if (effSrcFmt == FMT_Y0L2 && effDstFmt == FMT_NV12 &&
            cropX == 0 && cropY == 0 && cropW == dstW && cropH == dstH &&
            (dstW and 1) == 0 && (dstH and 1) == 0
        ) {
            val tileRowBytes = (dstW ushr 1) * 8
            val tileRows = dstH ushr 1
            require(srcStrideBytes >= tileRowBytes && dstStrideBytes >= dstW) {
                "Invalid Y0L2->NV12 stride: srcStride=$srcStrideBytes dstStride=$dstStrideBytes"
            }
            val srcSpan = (tileRows - 1L) * srcStrideBytes + tileRowBytes
            val dstYSpan = (dstH - 1L) * dstStrideBytes + dstW
            val dstUvSpan = (tileRows - 1L) * dstStrideBytes + dstW
            memory.check(srcAddr, srcSpan, false)
            memory.check(dstAddr, dstYSpan, true)
            memory.check(effDstUvAddr, dstUvSpan, true)
            if (direct != null && Avx2NativeScaler.isAvailable) {
                val sSeg = direct.sliceDirect(srcAddr, srcSpan, write = false)
                val dY = direct.sliceDirect(dstAddr, dstYSpan, write = true)
                val dUv = direct.sliceDirect(effDstUvAddr, dstUvSpan, write = true)
                if (sSeg != null && dY != null && dUv != null &&
                    Avx2NativeScaler.y0l2ToNv12Direct(sSeg, srcStrideBytes, dY, dUv, dstStrideBytes, dstStrideBytes, dstW, dstH)
                ) {
                    direct.notifyDirectWrite(dstAddr, dstYSpan)
                    direct.notifyDirectWrite(effDstUvAddr, dstUvSpan)
                    return
                }
            }
            val srcTiles = readDmaBytes(memory, srcAddr, srcSpan.toInt())
            val dstY = ByteArray(dstYSpan.toInt())
            val dstUv = ByteArray(dstUvSpan.toInt())
            unpackY0l2ToNv12Buffers(srcTiles, srcStrideBytes, dstY, dstUv, dstStrideBytes, dstStrideBytes, dstW, dstH)
            writeDmaBytes(memory, dstAddr, dstY)
            writeDmaBytes(memory, effDstUvAddr, dstUv)
            return
        }

        // General cross-format pipeline via canonical tightly-packed intermediate NV12 (cropW x cropH -> dstW x dstH)
        val midYStride = cropW
        val midUvStride = (cropW + 1) and 1.inv()
        val midUvH = (cropH + 1) ushr 1
        val midY = ByteArray(cropH * midYStride)
        val midUv = ByteArray(midUvH * midUvStride)

        when (effSrcFmt) {
            FMT_NV12 -> {
                val srcUvH = (cropH + 1) ushr 1
                val srcYBase = srcAddr + cropY.toLong() * srcStrideBytes + cropX.toLong()
                val srcUvBase = effSrcUvAddr + (cropY ushr 1).toLong() * srcStrideBytes + (cropX and 1.inv()).toLong()
                val sY = readDmaBytes(memory, srcYBase, ((cropH - 1L) * srcStrideBytes + cropW).toInt())
                val sUv = readDmaBytes(memory, srcUvBase, ((srcUvH - 1L) * srcStrideBytes + midUvStride).toInt())
                for (r in 0 until cropH) System.arraycopy(sY, r * srcStrideBytes, midY, r * midYStride, cropW)
                for (r in 0 until srcUvH) System.arraycopy(sUv, r * srcStrideBytes, midUv, r * midUvStride, midUvStride)
            }
            FMT_Y0L2 -> {
                val firstTileY = cropY ushr 1
                val lastTileY = (cropY + cropH - 1) ushr 1
                val tileRowBytes = ((cropX + cropW + 1) ushr 1) * 8
                val base = srcAddr + firstTileY.toLong() * srcStrideBytes
                val raw = readDmaBytes(memory, base, ((lastTileY - firstTileY).toLong() * srcStrideBytes + tileRowBytes).toInt())
                val bb = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
                for (y in 0 until cropH) {
                    val sy = cropY + y
                    val rowOff = (sy ushr 1 - firstTileY) * srcStrideBytes
                    val field = (sy and 1) * 4
                    for (x in 0 until cropW) {
                        val sx = cropX + x
                        val w = bb.getInt(rowOff + (sx ushr 1) * 8 + field)
                        midY[y * midYStride + x] = ((w ushr (2 + (sx and 1) * 20)) and 0xff).toByte()
                    }
                    if ((y and 1) == 0) {
                        val uvRow = (y ushr 1) * midUvStride
                        for (x in 0 until cropW step 2) {
                            val sx = cropX + x
                            val tileOff = rowOff + (sx ushr 1) * 8
                            midUv[uvRow + x] = ((bb.getInt(tileOff) ushr 12) and 0xff).toByte()
                            midUv[uvRow + x + 1] = ((bb.getInt(tileOff + 4) ushr 12) and 0xff).toByte()
                        }
                    }
                }
            }
            else -> { // FMT_YYUV422
                val srcRowBytes = ((cropX + cropW + 1) and 1.inv()) * 2
                val base = srcAddr + cropY.toLong() * srcStrideBytes
                val raw = readDmaBytes(memory, base, ((cropH - 1L) * srcStrideBytes + srcRowBytes).toInt())
                for (y in 0 until cropH) {
                    val rowOff = y * srcStrideBytes
                    for (x in 0 until cropW) {
                        val sx = cropX + x
                        val off = rowOff + (sx and 1.inv()) * 2 + (sx and 1)
                        midY[y * midYStride + x] = raw[off]
                    }
                    if ((y and 1) == 0) {
                        val nextRowOff = minOf(y + 1, cropH - 1) * srcStrideBytes
                        val uvRow = (y ushr 1) * midUvStride
                        for (x in 0 until cropW step 2) {
                            val sx = (cropX + x) and 1.inv()
                            val c0 = rowOff + sx * 2 + 2
                            val c1 = nextRowOff + sx * 2 + 2
                            val cb = ((raw[c0].toInt() and 0xff) + (raw[c1].toInt() and 0xff) + 1) ushr 1
                            val cr = ((raw[c0 + 1].toInt() and 0xff) + (raw[c1 + 1].toInt() and 0xff) + 1) ushr 1
                            midUv[uvRow + x] = cb.toByte()
                            midUv[uvRow + x + 1] = cr.toByte()
                        }
                    }
                }
            }
        }

        // Scale canonical NV12 (cropW x cropH -> dstW x dstH) via AVX2 ASM when available
        val scaledYStride = dstW
        val scaledUvStride = (dstW + 1) and 1.inv()
        val scaledUvH = (dstH + 1) ushr 1
        val scaledY: ByteArray
        val scaledUv: ByteArray
        if (cropW == dstW && cropH == dstH) {
            scaledY = midY
            scaledUv = midUv
        } else {
            scaledY = ByteArray(dstH * scaledYStride)
            scaledUv = ByteArray(scaledUvH * scaledUvStride)
            scaleNv12Buffers(
                midY, midUv, cropW, cropH, midYStride, midUvStride,
                scaledY, scaledUv, dstW, dstH, scaledYStride, scaledUvStride,
            )
        }

        when (effDstFmt) {
            FMT_NV12 -> {
                require(dstStrideBytes >= dstW) { "Invalid NV12 dstStride=$dstStrideBytes for dstW=$dstW" }
                val dstYSpan = (dstH - 1L) * dstStrideBytes + dstW
                val dstUvSpan = (scaledUvH - 1L) * dstStrideBytes + scaledUvStride
                val outY = ByteArray(dstYSpan.toInt())
                val outUv = ByteArray(dstUvSpan.toInt())
                for (r in 0 until dstH) System.arraycopy(scaledY, r * scaledYStride, outY, r * dstStrideBytes, dstW)
                for (r in 0 until scaledUvH) System.arraycopy(scaledUv, r * scaledUvStride, outUv, r * dstStrideBytes, scaledUvStride)
                writeDmaBytes(memory, dstAddr, outY)
                writeDmaBytes(memory, effDstUvAddr, outUv)
            }
            FMT_YYUV422 -> {
                val rowBytes = ((dstW + 1) and 1.inv()) * 2
                require(dstStrideBytes >= rowBytes) { "Invalid YYUV422 dstStride=$dstStrideBytes" }
                val outSpan = (dstH - 1L) * dstStrideBytes + rowBytes
                val out = ByteArray(outSpan.toInt())
                for (y in 0 until dstH) {
                    val yOff = y * scaledYStride
                    val uvOff = (y ushr 1) * scaledUvStride
                    val dOff = y * dstStrideBytes
                    var x = 0
                    while (x < dstW) {
                        val y0 = scaledY[yOff + x]
                        val y1 = scaledY[yOff + minOf(x + 1, dstW - 1)]
                        val cb = scaledUv[uvOff + (x and 1.inv())]
                        val cr = scaledUv[uvOff + (x and 1.inv()) + 1]
                        val p = dOff + x * 2
                        out[p] = y0
                        out[p + 1] = y1
                        out[p + 2] = cb
                        out[p + 3] = cr
                        x += 2
                    }
                }
                writeDmaBytes(memory, dstAddr, out)
            }
            FMT_Y0L2 -> {
                val tileCols = (dstW + 1) ushr 1
                val tileRows = (dstH + 1) ushr 1
                val tileRowBytes = tileCols * 8
                require(dstStrideBytes >= tileRowBytes) { "Invalid Y0L2 dstStride=$dstStrideBytes" }
                val outSpan = (tileRows - 1L) * dstStrideBytes + tileRowBytes
                val out = ByteArray(outSpan.toInt())
                val bb = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN)
                for (tr in 0 until tileRows) {
                    val y0Row = (tr * 2) * scaledYStride
                    val y1Row = minOf(tr * 2 + 1, dstH - 1) * scaledYStride
                    val uvRow = tr * scaledUvStride
                    val dRow = tr * dstStrideBytes
                    for (tc in 0 until tileCols) {
                        val x0 = tc * 2
                        val x1 = minOf(x0 + 1, dstW - 1)
                        val y00 = scaledY[y0Row + x0].toInt() and 0xff
                        val y01 = scaledY[y0Row + x1].toInt() and 0xff
                        val y10 = scaledY[y1Row + x0].toInt() and 0xff
                        val y11 = scaledY[y1Row + x1].toInt() and 0xff
                        val cb = scaledUv[uvRow + tc * 2].toInt() and 0xff
                        val cr = scaledUv[uvRow + tc * 2 + 1].toInt() and 0xff
                        bb.putInt(dRow + tc * 8, (y00 shl 2) or (cb shl 12) or (y01 shl 22))
                        bb.putInt(dRow + tc * 8 + 4, (y10 shl 2) or (cr shl 12) or (y11 shl 22))
                    }
                }
                writeDmaBytes(memory, dstAddr, out)
            }
        }
    }

    private fun readDmaBytes(memory: DmaMemory, addr: Long, len: Int): ByteArray {
        val buf = ByteArray(len)
        var done = 0
        while (done < len) {
            val chunk = minOf(DMA_CHUNK_BYTES, len - done)
            val slice = ByteBuffer.wrap(buf, done, chunk)
            memory.read(addr + done.toLong(), slice)
            require(slice.remaining() == 0) { "Incomplete RESZ DMA read" }
            done += chunk
        }
        return buf
    }

    private fun writeDmaBytes(memory: DmaMemory, addr: Long, buf: ByteArray) {
        var done = 0
        while (done < buf.size) {
            val chunk = minOf(DMA_CHUNK_BYTES, buf.size - done)
            val slice = ByteBuffer.wrap(buf, done, chunk)
            memory.write(addr + done.toLong(), slice)
            require(slice.remaining() == 0) { "Incomplete RESZ DMA write" }
            done += chunk
        }
    }

    private fun scaleNv12Buffers(
        srcY: ByteArray, srcUv: ByteArray, srcW: Int, srcH: Int, srcYStride: Int, srcUvStride: Int,
        dstY: ByteArray, dstUv: ByteArray, dstW: Int, dstH: Int, dstYStride: Int, dstUvStride: Int,
    ) {
        if (Avx2NativeScaler.isAvailable &&
            Avx2NativeScaler.scaleNv12Direct(
                MemorySegment.ofArray(srcY), MemorySegment.ofArray(srcUv),
                srcW, srcH, srcYStride, srcUvStride,
                MemorySegment.ofArray(dstY), MemorySegment.ofArray(dstUv),
                dstW, dstH, dstYStride, dstUvStride,
            )
        ) {
            return
        }
        // Pure-Kotlin Q16.16/Q6/Q7 scalar fallback (bit-exact with fuji_isp_avx2_nv12_scale_{y,uv}_row)
        val yStep = if (dstH > 1 && srcH > 1) ((srcH - 1).toLong() shl 16) / (dstH - 1).toLong() else 0L
        val xStep = if (dstW > 1 && srcW > 1) ((srcW - 1).toLong() shl 16) / (dstW - 1).toLong() else 0L
        for (dy in 0 until dstH) {
            val yp = dy.toLong() * yStep
            val sy0 = (yp ushr 16).toInt().coerceAtMost(srcH - 1)
            val sy1 = (sy0 + 1).coerceAtMost(srcH - 1)
            val wy = ((yp ushr 9) and 127L).toInt()
            val cy = 128 - wy
            val r0 = sy0 * srcYStride
            val r1 = sy1 * srcYStride
            val dRow = dy * dstYStride
            var xp = 0L
            for (dx in 0 until dstW) {
                val x0 = (xp ushr 16).toInt().coerceAtMost(srcW - 1)
                val x1 = (x0 + 1).coerceAtMost(srcW - 1)
                val wx = ((xp ushr 10) and 63L).toInt()
                val cx = 64 - wx
                val h0 = ((srcY[r0 + x0].toInt() and 0xff) * cx + (srcY[r0 + x1].toInt() and 0xff) * wx + 32) ushr 6
                val h1 = ((srcY[r1 + x0].toInt() and 0xff) * cx + (srcY[r1 + x1].toInt() and 0xff) * wx + 32) ushr 6
                dstY[dRow + dx] = ((h0 * cy + h1 * wy + 64) ushr 7).toByte()
                xp += xStep
            }
        }
        val srcUvH = (srcH + 1) ushr 1
        val dstUvH = (dstH + 1) ushr 1
        val srcUvP = (srcW + 1) ushr 1
        val dstUvP = (dstW + 1) ushr 1
        val uvYStep = if (dstUvH > 1 && srcUvH > 1) ((srcUvH - 1).toLong() shl 16) / (dstUvH - 1).toLong() else 0L
        val uvXStep = if (dstUvP > 1 && srcUvP > 1) ((srcUvP - 1).toLong() shl 16) / (dstUvP - 1).toLong() else 0L
        for (dy in 0 until dstUvH) {
            val yp = dy.toLong() * uvYStep
            val sy0 = (yp ushr 16).toInt().coerceAtMost(srcUvH - 1)
            val sy1 = (sy0 + 1).coerceAtMost(srcUvH - 1)
            val wy = ((yp ushr 9) and 127L).toInt()
            val cy = 128 - wy
            val r0 = sy0 * srcUvStride
            val r1 = sy1 * srcUvStride
            val dRow = dy * dstUvStride
            var xp = 0L
            for (dx in 0 until dstUvP) {
                val x0 = (xp ushr 16).toInt().coerceAtMost(srcUvP - 1)
                val x1 = (x0 + 1).coerceAtMost(srcUvP - 1)
                val wx = ((xp ushr 10) and 63L).toInt()
                val cx = 64 - wx
                val o0 = x0 shl 1
                val o1 = x1 shl 1
                val hu0 = ((srcUv[r0 + o0].toInt() and 0xff) * cx + (srcUv[r0 + o1].toInt() and 0xff) * wx + 32) ushr 6
                val hu1 = ((srcUv[r1 + o0].toInt() and 0xff) * cx + (srcUv[r1 + o1].toInt() and 0xff) * wx + 32) ushr 6
                val hv0 = ((srcUv[r0 + o0 + 1].toInt() and 0xff) * cx + (srcUv[r0 + o1 + 1].toInt() and 0xff) * wx + 32) ushr 6
                val hv1 = ((srcUv[r1 + o0 + 1].toInt() and 0xff) * cx + (srcUv[r1 + o1 + 1].toInt() and 0xff) * wx + 32) ushr 6
                dstUv[dRow + (dx shl 1)] = ((hu0 * cy + hu1 * wy + 64) ushr 7).toByte()
                dstUv[dRow + (dx shl 1) + 1] = ((hv0 * cy + hv1 * wy + 64) ushr 7).toByte()
                xp += uvXStep
            }
        }
    }

    private fun unpackY0l2ToNv12Buffers(
        srcTiles: ByteArray, srcStride: Int,
        dstY: ByteArray, dstUv: ByteArray, dstYStride: Int, dstUvStride: Int,
        width: Int, height: Int,
    ) {
        if (Avx2NativeScaler.isAvailable &&
            Avx2NativeScaler.y0l2ToNv12Direct(
                MemorySegment.ofArray(srcTiles), srcStride,
                MemorySegment.ofArray(dstY), MemorySegment.ofArray(dstUv),
                dstYStride, dstUvStride, width, height,
            )
        ) {
            return
        }
        val bb = ByteBuffer.wrap(srcTiles).order(ByteOrder.LITTLE_ENDIAN)
        val tileCols = width ushr 1
        val tileRows = height ushr 1
        for (tr in 0 until tileRows) {
            val sRow = tr * srcStride
            val y0Row = (tr * 2) * dstYStride
            val y1Row = (tr * 2 + 1) * dstYStride
            val uvRow = tr * dstUvStride
            for (tc in 0 until tileCols) {
                val w0 = bb.getInt(sRow + tc * 8)
                val w1 = bb.getInt(sRow + tc * 8 + 4)
                dstY[y0Row + tc * 2] = ((w0 ushr 2) and 0xff).toByte()
                dstY[y0Row + tc * 2 + 1] = ((w0 ushr 22) and 0xff).toByte()
                dstY[y1Row + tc * 2] = ((w1 ushr 2) and 0xff).toByte()
                dstY[y1Row + tc * 2 + 1] = ((w1 ushr 22) and 0xff).toByte()
                dstUv[uvRow + tc * 2] = ((w0 ushr 12) and 0xff).toByte()
                dstUv[uvRow + tc * 2 + 1] = ((w1 ushr 12) and 0xff).toByte()
            }
        }
    }

    /** Movie RECC_S feeds RESZ a 10-bit Y0L2 surface. Each pixel quad occupies two LE words. */
    private fun scaleMovieTiles(
        memory: DmaMemory, srcAddr: Long, srcStride: Int, cropX: Int, cropY: Int, cropW: Int, cropH: Int,
        dstAddr: Long, dstStride: Int, width: Int, height: Int, asyncAllowed: Boolean = false,
    ) {
        val firstTileX = cropX / 2
        val firstTileY = cropY / 2
        val sourceRows = (cropY + cropH - 1) / 2 - firstTileY + 1
        val sourceRowBytes = ((cropX + cropW - 1) / 2 - firstTileX + 1) * 8
        val targetRowBytes = ((width + 1) / 2) * 8
        val sourceStart = srcAddr + firstTileY.toLong() * srcStride + firstTileX * 8
        val sourceSpan = (sourceRows - 1L) * srcStride + sourceRowBytes
        val targetSpan = ((height - 1L) / 2) * dstStride + targetRowBytes
        require(srcStride >= firstTileX * 8 + sourceRowBytes && dstStride >= targetRowBytes)
        require(sourceSpan in 1..MAX_PIXEL_DMA_BYTES && targetSpan in 1..MAX_PIXEL_DMA_BYTES)
        memory.check(sourceStart, sourceSpan, false)
        memory.check(dstAddr, targetSpan, true)
        val direct = memory as? DirectGuestRamPort
        val directSrc = direct?.sliceDirect(sourceStart, sourceSpan, write = false)
        val directDst = direct?.sliceDirect(dstAddr, targetSpan, write = true)
        val disjoint = sourceStart + sourceSpan <= dstAddr || dstAddr + targetSpan <= sourceStart
        if (asyncAllowed && directSrc != null && directDst != null && disjoint && NativeRuntimeSimdBridge.isScaleMovieTilesAvailable) {
            val worker = AsyncPipelineFences.scalerE000Thread()
            if (directSrc.isAccessibleBy(worker) && directDst.isAccessibleBy(worker)) {
                val ispTicket = AsyncPipelineFences.currentIspTicket()
                val f000Ticket = maxOf(
                    AsyncPipelineFences.overlappingScalerF000Ticket(sourceStart, sourceSpan),
                    AsyncPipelineFences.overlappingScalerF000Ticket(dstAddr, targetSpan),
                )
                direct.notifyDirectWrite(dstAddr, targetSpan)
                AsyncPipelineFences.submitScalerE000(sourceStart, sourceSpan, dstAddr, targetSpan) {
                    AsyncPipelineFences.awaitIspTicket(ispTicket)
                    if (f000Ticket > 0L) AsyncPipelineFences.awaitScalerF000Ticket(f000Ticket)
                    check(
                        NativeRuntimeSimdBridge.scaleMovieTilesDirect(
                            src = directSrc,
                            dst = directDst,
                            srcStride = srcStride,
                            dstStride = dstStride,
                            cropX = cropX,
                            cropY = cropY,
                            cropW = cropW,
                            cropH = cropH,
                            width = width,
                            height = height,
                            threads = 4,
                        ),
                    ) { "Async scaleMovieTilesDirect failed" }
                }
                return
            }
        }
        AsyncPipelineFences.awaitIsp()
        AsyncPipelineFences.awaitScaler()
        if (directSrc != null && directDst != null && disjoint &&
            NativeRuntimeSimdBridge.scaleMovieTilesDirect(
                src = directSrc,
                dst = directDst,
                srcStride = srcStride,
                dstStride = dstStride,
                cropX = cropX,
                cropY = cropY,
                cropW = cropW,
                cropH = cropH,
                width = width,
                height = height,
            )
        ) {
            direct.notifyDirectWrite(dstAddr, targetSpan)
            return
        }
        // Gather only active bytes. The 4K recording ring pads a 15,552-byte tile row to 36,864.
        // Gathering the crop first also preserves a source that overlaps the destination.
        val sourceSize = sourceRows * sourceRowBytes
        if (movieSource.size < sourceSize) movieSource = ByteArray(sourceSize)
        if (movieTileRow.size < targetRowBytes) movieTileRow = ByteArray(targetRowBytes)
        val src = ByteBuffer.wrap(movieSource).order(ByteOrder.LITTLE_ENDIAN)
        for (row in 0 until sourceRows) {
            src.limit((row + 1) * sourceRowBytes).position(row * sourceRowBytes)
            memory.read(sourceStart + row.toLong() * srcStride, src)
        }
        val dst = ByteBuffer.wrap(movieTileRow).order(ByteOrder.LITTLE_ENDIAN)
        val xSamples = IntArray((width + 1) and -2) { x -> cropX + (minOf(x, width - 1).toLong() * cropW / width).toInt() }
        fun field(tile: Long, shift: Int) = (tile ushr shift).toInt() and 1023
        for (dy in 0 until height step 2) {
            val sy0 = cropY + (dy.toLong() * cropH / height).toInt()
            val sy1 = cropY + (minOf(dy + 1, height - 1).toLong() * cropH / height).toInt()
            val top = (sy0 / 2 - firstTileY) * sourceRowBytes
            val bottom = (sy1 / 2 - firstTileY) * sourceRowBytes
            dst.clear()
            for (dx in xSamples.indices step 2) {
                val x0 = xSamples[dx]
                val x1 = xSamples[dx + 1]
                val a = (x0 / 2 - firstTileX) * 8
                val b = (x1 / 2 - firstTileX) * 8
                val tile00 = src.getLong(top + a)
                val tile01 = src.getLong(top + b)
                val tile10 = src.getLong(bottom + a)
                val tile11 = src.getLong(bottom + b)
                val y00 = field(tile00, (sy0 and 1) * 32 + (x0 and 1) * 20)
                val y01 = field(tile01, (sy0 and 1) * 32 + (x1 and 1) * 20)
                val y10 = field(tile10, (sy1 and 1) * 32 + (x0 and 1) * 20)
                val y11 = field(tile11, (sy1 and 1) * 32 + (x1 and 1) * 20)
                // Both chroma components cover the same four scaled luma locations.
                val cb = (field(tile00, 10) + field(tile01, 10) + field(tile10, 10) + field(tile11, 10) + 2) / 4
                val cr = (field(tile00, 42) + field(tile01, 42) + field(tile10, 42) + field(tile11, 42) + 2) / 4
                dst.putInt(y00 or (cb shl 10) or (y01 shl 20))
                dst.putInt(y10 or (cr shl 10) or (y11 shl 20))
            }
            dst.flip()
            memory.write(dstAddr + (dy / 2).toLong() * dstStride, dst)
        }
    }

    /** Playback RESZ reads the VPU's 2x2 Y0L2 surface and writes packed 8-bit UYVY to the LCD plane. */
    private fun readMovieTiles(
        memory: DmaMemory, srcAddr: Long, srcStride: Int, cropX: Int, cropY: Int, cropW: Int, cropH: Int,
        dstAddr: Long, dstStride: Int, width: Int, height: Int,
    ) {
        val rowBytes = ((width + 1) and -2) * 2
        val firstTileRow = cropY / 2
        val lastTileRow = (cropY + cropH - 1) / 2
        val tileRowBytes = ((cropX + cropW + 1) / 2) * 8
        require(srcStride >= tileRowBytes && dstStride >= rowBytes)
        val srcSpan = (lastTileRow - firstTileRow).toLong() * srcStride + tileRowBytes
        val dstSpan = (height - 1L) * dstStride + rowBytes
        require(srcSpan in 1..MAX_PIXEL_DMA_BYTES && dstSpan in 1..MAX_PIXEL_DMA_BYTES)
        val base = srcAddr + firstTileRow.toLong() * srcStride
        memory.check(base, srcSpan, false)
        memory.check(dstAddr, dstSpan, true)
        val directRam = memory as? DirectGuestRamPort
        val direct = directRam?.sliceDirect(base, srcSpan, write = false)
        val directDst = directRam?.sliceDirect(dstAddr, dstSpan, write = true)
        val disjoint = base + srcSpan <= dstAddr || dstAddr + dstSpan <= base
        if (direct != null && directDst != null && disjoint &&
            NativeRuntimeSimdBridge.unpackMovieTilesDirect(
                src = direct,
                dst = directDst,
                srcStride = srcStride,
                dstStride = dstStride,
                firstTileRow = firstTileRow,
                cropX = cropX,
                cropY = cropY,
                cropW = cropW,
                cropH = cropH,
                width = width,
                height = height,
            )
        ) {
            directRam.notifyDirectWrite(dstAddr, dstSpan)
            return
        }
        val tileWords = direct?.asByteBuffer() ?: run {
            if (movieSource.size < srcSpan) movieSource = ByteArray(srcSpan.toInt())
            val bytes = ByteBuffer.wrap(movieSource, 0, srcSpan.toInt())
            val bandBytes = (DMA_CHUNK_BYTES / srcStride) * srcStride
            var offset = 0
            while (offset < srcSpan) {
                val count = minOf(bandBytes, srcSpan.toInt() - offset)
                val band = bytes.slice(offset, count)
                memory.read(base + offset, band)
                check(!band.hasRemaining()) { "Incomplete playback tile DMA read" }
                offset += count
            }
            bytes
        }
        tileWords.order(ByteOrder.LITTLE_ENDIAN)
        if (playbackUyvy.size < rowBytes * height) playbackUyvy = ByteArray(rowBytes * height)
        val xSamples = IntArray((width + 1) and -2) { x ->
            cropX + (minOf(x, width - 1).toLong() * cropW / width).toInt()
        }
        var dst = 0
        for (y in 0 until height) {
            val sy = cropY + (y.toLong() * cropH / height).toInt()
            val row = (sy / 2 - firstTileRow) * srcStride
            val field = (sy and 1) * 4
            for (x in xSamples.indices step 2) {
                val a = xSamples[x]
                val b = xSamples[x + 1]
                val tileA = row + (a / 2) * 8
                val tileB = row + (b / 2) * 8
                val y0 = tileWords.getInt(tileA + field) ushr (2 + (a and 1) * 20)
                val y1 = tileWords.getInt(tileB + field) ushr (2 + (b and 1) * 20)
                fun chroma(delta: Int): Byte {
                    val ca = (tileWords.getInt(tileA + delta) ushr 12) and 255
                    val cb = (tileWords.getInt(tileB + delta) ushr 12) and 255
                    return ((ca + cb + 1) / 2).toByte()
                }
                playbackUyvy[dst++] = y0.toByte()
                playbackUyvy[dst++] = y1.toByte()
                playbackUyvy[dst++] = chroma(0)
                playbackUyvy[dst++] = chroma(4)
            }
        }
        val rowsPerWrite = if (dstStride == rowBytes) DMA_CHUNK_BYTES / rowBytes else 1
        var y = 0
        while (y < height) {
            val rows = minOf(rowsPerWrite, height - y)
            val band = ByteBuffer.wrap(playbackUyvy, y * rowBytes, rows * rowBytes)
            memory.write(dstAddr + y.toLong() * dstStride, band)
            check(!band.hasRemaining()) { "Incomplete playback UYVY DMA write" }
            y += rows
        }
    }

    private fun writeMovieTiles(
        memory: DmaMemory, srcAddr: Long, srcStride: Int, cropX: Int, cropY: Int, cropW: Int, cropH: Int,
        dstAddr: Long, dstStride: Int, width: Int, height: Int, asyncAllowed: Boolean = false,
    ) {
        val tileRowBytes = ((width + 1) / 2) * 8
        val srcRowBytes = ((cropX + cropW + 1) and -2) * 2
        require(srcStride >= srcRowBytes && dstStride >= tileRowBytes)
        val srcSpan = (cropH - 1L) * srcStride + srcRowBytes
        val dstSpan = ((height - 1L) / 2) * dstStride + tileRowBytes
        require(srcSpan in 1..MAX_PIXEL_DMA_BYTES && dstSpan in 1..MAX_PIXEL_DMA_BYTES)
        val srcBase = srcAddr + cropY.toLong() * srcStride
        memory.check(srcBase, srcSpan, false)
        memory.check(dstAddr, dstSpan, true)
        val direct = memory as? DirectGuestRamPort
        val directSrc = direct?.sliceDirect(srcBase, srcSpan, write = false)
        val directDst = direct?.sliceDirect(dstAddr, dstSpan, write = true)
        val disjoint = srcBase + srcSpan <= dstAddr || dstAddr + dstSpan <= srcBase
        if (asyncAllowed && directSrc != null && directDst != null && disjoint && NativeRuntimeSimdBridge.isAvailable) {
            val worker = AsyncPipelineFences.scalerE000Thread()
            if (directSrc.isAccessibleBy(worker) && directDst.isAccessibleBy(worker)) {
                val ispTicket = AsyncPipelineFences.currentIspTicket()
                direct.notifyDirectWrite(dstAddr, dstSpan)
                AsyncPipelineFences.submitScalerE000(srcBase, srcSpan, dstAddr, dstSpan) {
                    AsyncPipelineFences.awaitIspTicket(ispTicket)
                    check(
                        NativeRuntimeSimdBridge.packMovieTilesDirect(
                            src = directSrc,
                            dst = directDst,
                            srcStride = srcStride,
                            dstStride = dstStride,
                            cropX = cropX,
                            cropW = cropW,
                            cropH = cropH,
                            width = width,
                            height = height,
                            threads = 4,
                        ),
                    ) { "Async packMovieTilesDirect failed" }
                }
                return
            }
        }
        AsyncPipelineFences.awaitIsp()
        AsyncPipelineFences.awaitScalerE000()
        if (directSrc != null && directDst != null && disjoint &&
            NativeRuntimeSimdBridge.packMovieTilesDirect(
                src = directSrc,
                dst = directDst,
                srcStride = srcStride,
                dstStride = dstStride,
                cropX = cropX,
                cropW = cropW,
                cropH = cropH,
                width = width,
                height = height,
            )
        ) {
            direct.notifyDirectWrite(dstAddr, dstSpan)
            return
        }
        val src: ByteArray
        if (directSrc != null) {
            if (movieSource.size < srcSpan) movieSource = ByteArray(srcSpan.toInt())
            src = movieSource
            MemorySegment.copy(directSrc, ValueLayout.JAVA_BYTE, 0L, src, 0, srcSpan.toInt())
        } else {
            if (movieSource.size < srcSpan) movieSource = ByteArray(srcSpan.toInt())
            src = movieSource
            memory.read(srcBase, ByteBuffer.wrap(src, 0, srcSpan.toInt()))
        }
        val pairCount = (width + 1) ushr 1
        val hLong = height.toLong()
        val cropHLong = cropH.toLong()
        if (movieTileRow.size < tileRowBytes) movieTileRow = ByteArray(tileRowBytes)
        val rowArr = movieTileRow
        val dstStrideLong = dstStride.toLong()
        val oneToOneX = cropW == width && (cropX and 1) == 0 && (width and 1) == 0
        if (oneToOneX) {
            val cropByteOff = cropX shl 1
            var dy = 0
            var rowDstBase = 0L
            while (dy < height) {
                val top = (dy.toLong() * cropHLong / hLong).toInt() * srcStride + cropByteOff
                val bottom = (minOf(dy + 1, height - 1).toLong() * cropHLong / hLong).toInt() * srcStride + cropByteOff
                var sTop = top
                var sBot = bottom
                var pos = 0
                for (p in 0 until pairCount) {
                    val tw = INT_LE_ARRAY_HANDLE.get(src, sTop) as Int
                    val bw = INT_LE_ARRAY_HANDLE.get(src, sBot) as Int
                    sTop += 4
                    sBot += 4
                    // YYUV422 packed [Y0, Y1, Cb, Cr] -> LE 32-bit word 0xCr_Cb_Y1_Y0
                    val cb = (((tw ushr 16) and 0xff) + ((bw ushr 16) and 0xff) + 1) ushr 1
                    val cr = ((tw ushr 24) + (bw ushr 24) + 1) ushr 1
                    val w0 = ((tw and 0xff) shl 2) or (cb shl 12) or (((tw ushr 8) and 0xff) shl 22)
                    val w1 = ((bw and 0xff) shl 2) or (cr shl 12) or (((bw ushr 8) and 0xff) shl 22)
                    LONG_LE_ARRAY_HANDLE.set(rowArr, pos, (w0.toLong() and 0xffffffffL) or (w1.toLong() shl 32))
                    pos += 8
                }
                if (directDst != null) {
                    MemorySegment.copy(rowArr, 0, directDst, ValueLayout.JAVA_BYTE, rowDstBase, tileRowBytes)
                    rowDstBase += dstStrideLong
                } else {
                    memory.write(dstAddr + (dy ushr 1).toLong() * dstStrideLong, ByteBuffer.wrap(rowArr, 0, tileRowBytes))
                }
                dy += 2
            }
            if (directDst != null) direct.notifyDirectWrite(dstAddr, dstSpan)
            return
        }
        val cacheKey = (cropX.toLong() shl 32) or ((cropW.toLong() and 0xffffL) shl 16) or (width.toLong() and 0xffffL)
        if (movieTileCacheKey != cacheKey || movieTileX0Off.size < pairCount) {
            movieTileX0Off = IntArray(pairCount)
            movieTileX1Off = IntArray(pairCount)
            movieTileChromaOff = IntArray(pairCount)
            val wLong = width.toLong()
            val cropWLong = cropW.toLong()
            for (p in 0 until pairCount) {
                val dx = p shl 1
                val x0 = (cropX + dx.toLong() * cropWLong / wLong).toInt()
                val x1 = (cropX + minOf(dx + 1, width - 1).toLong() * cropWLong / wLong).toInt()
                movieTileX0Off[p] = ((x0 and -2) shl 1) + (x0 and 1)
                movieTileX1Off[p] = ((x1 and -2) shl 1) + (x1 and 1)
                movieTileChromaOff[p] = ((x0 and -2) shl 1) + 2
            }
            movieTileCacheKey = cacheKey
        }
        val x0Off = movieTileX0Off
        val x1Off = movieTileX1Off
        val chromaOff = movieTileChromaOff
        var dy = 0
        var rowDstBase = 0L
        while (dy < height) {
            val top = (dy.toLong() * cropHLong / hLong).toInt() * srcStride
            val bottom = (minOf(dy + 1, height - 1).toLong() * cropHLong / hLong).toInt() * srcStride
            var pos = 0
            if (top == bottom) {
                for (p in 0 until pairCount) {
                    val ch = top + chromaOff[p]
                    val y0Val = src[top + x0Off[p]].toInt() and 255
                    val y1Val = src[top + x1Off[p]].toInt() and 255
                    val cb = src[ch].toInt() and 255
                    val cr = src[ch + 1].toInt() and 255
                    val yBase = (y0Val shl 2) or (y1Val shl 22)
                    val w0 = yBase or (cb shl 12)
                    val w1 = yBase or (cr shl 12)
                    LONG_LE_ARRAY_HANDLE.set(rowArr, pos, (w0.toLong() and 0xffffffffL) or (w1.toLong() shl 32))
                    pos += 8
                }
            } else {
                for (p in 0 until pairCount) {
                    val y0 = x0Off[p]
                    val y1 = x1Off[p]
                    val ch = chromaOff[p]
                    val topCh = top + ch
                    val botCh = bottom + ch
                    val cb = ((src[topCh].toInt() and 255) + (src[botCh].toInt() and 255) + 1) ushr 1
                    val cr = ((src[topCh + 1].toInt() and 255) + (src[botCh + 1].toInt() and 255) + 1) ushr 1
                    val w0 = ((src[top + y0].toInt() and 255) shl 2) or (cb shl 12) or ((src[top + y1].toInt() and 255) shl 22)
                    val w1 = ((src[bottom + y0].toInt() and 255) shl 2) or (cr shl 12) or ((src[bottom + y1].toInt() and 255) shl 22)
                    LONG_LE_ARRAY_HANDLE.set(rowArr, pos, (w0.toLong() and 0xffffffffL) or (w1.toLong() shl 32))
                    pos += 8
                }
            }
            if (directDst != null) {
                MemorySegment.copy(rowArr, 0, directDst, ValueLayout.JAVA_BYTE, rowDstBase, tileRowBytes)
                rowDstBase += dstStrideLong
            } else {
                memory.write(dstAddr + (dy ushr 1).toLong() * dstStrideLong, ByteBuffer.wrap(rowArr, 0, tileRowBytes))
            }
            dy += 2
        }
        if (directDst != null) direct.notifyDirectWrite(dstAddr, dstSpan)
    }

    private fun synthesizeHighAxiSourceToUyvyDst(
        tick: Long,
        memory: DmaMemory,
        sensor: SensorPort,
        lens: LensParameters?,
        exposurePort: Imx461ExposurePort?,
        hwSrcW: Int,
        hwSrcH: Int,
        hwCropX: Int,
        hwCropY: Int,
        hwCropW: Int,
        hwCropH: Int,
        dstAddr: Long,
        dstW: Int,
        dstH: Int,
        dstStrideBytes: Int,
    ) {
        val evenW = dstW and 1.inv()
        if (evenW < 2 || dstH < 1 || dstStrideBytes < evenW * 2) return
        val dstSpan = ((dstH - 1).toLong() * dstStrideBytes) + evenW.toLong() * 2L
        if (dstSpan !in 1L..MAX_PIXEL_DMA_BYTES || dstAddr !in 1L..(0x1_0000_0000L - dstSpan)) return
        try {
            memory.check(dstAddr, dstSpan, true)
        } catch (_: IllegalArgumentException) {
            return
        }

        val rawCapacity = maxOf(MAX_SYNTH_SENSOR_BYTES, evenW * dstH * 2)
        val rawBytes = rawSensorScratch?.takeIf { it.size >= rawCapacity }
            ?: ByteArray(rawCapacity).also { rawSensorScratch = it }
        val rawBuf = ByteBuffer.wrap(rawBytes).order(ByteOrder.LITTLE_ENDIAN)
        val effExp = Imx461ExposurePort.computeEffectiveExposure(exposurePort, NOMINAL_DURATION_NANOS, NOMINAL_ISO)
        if ((exposurePort == null || !exposurePort.hasExposureRegs) && !warnedNominalExposureFallback) {
            warnedNominalExposureFallback = true
            LOGGER.warn("[FALLBACK][ImageScalerE000] Imx461ExposurePort unavailable/unprogrammed for high-AXI synthesis; using nominal duration={}ns iso={}", effExp.durationNanos, effExp.iso)
        }
        val exposedBytes = try {
            sensor.expose(Exposure(tick, effExp.durationNanos, effExp.iso, lens ?: DEFAULT_LENS), rawBuf)
        } catch (_: IllegalStateException) {
            return
        }
        if (exposedBytes <= 0) return

        val candidateDims = listOf(
            1024 to 576,
            1024 to 768,
            640 to 480,
            1280 to 960,
            1920 to 1080,
            evenW to dstH,
        )
        val matched = candidateDims.firstOrNull { (w, h) -> w * h * 2 == exposedBytes }
            ?.let { (w, h) -> Triple(w, h, true) }
            ?: candidateDims.firstOrNull { (w, h) -> w * h == exposedBytes }
                ?.let { (w, h) -> Triple(w, h, false) }
            ?: return

        val (srcW, srcH, is16Bit) = matched
        // Map firmware RESZ crop (E010/E014) proportionally onto optical sensor frame, then aspect-match
        // ("cover" center-crop) to evenW:dstH so STILL review & thumbnails never get black letterbox bars (BUG-V3-2-4).
        val normCropX = if (hwSrcW > 0) ((hwCropX.toDouble() / hwSrcW) * srcW).roundToInt().coerceIn(0, srcW - 2) else 0
        val normCropY = if (hwSrcH > 0) ((hwCropY.toDouble() / hwSrcH) * srcH).roundToInt().coerceIn(0, srcH - 2) else 0
        val normCropW = if (hwSrcW > 0) ((hwCropW.toDouble() / hwSrcW) * srcW).roundToInt().coerceIn(2, srcW - normCropX) else srcW
        val normCropH = if (hwSrcH > 0) ((hwCropH.toDouble() / hwSrcH) * srcH).roundToInt().coerceIn(2, srcH - normCropY) else srcH
        val cropAspect = normCropW.toDouble() / normCropH.toDouble()
        val dstAspect = evenW.toDouble() / dstH.toDouble()
        val fitCropW: Int
        val fitCropH: Int
        if (cropAspect > dstAspect + 1e-4) {
            fitCropH = normCropH
            fitCropW = (normCropH.toDouble() * dstAspect).roundToInt().coerceIn(2, normCropW)
        } else if (dstAspect > cropAspect + 1e-4) {
            fitCropW = normCropW
            fitCropH = (normCropW.toDouble() / dstAspect).roundToInt().coerceIn(2, normCropH)
        } else {
            fitCropW = normCropW
            fitCropH = normCropH
        }
        val bayerX = (normCropX + (normCropW - fitCropW) / 2).coerceIn(0, srcW - 2) and 1.inv()
        val bayerY = (normCropY + (normCropH - fitCropH) / 2).coerceIn(0, srcH - 2) and 1.inv()
        val bayerW = (fitCropW and 1.inv()).coerceIn(2, srcW - bayerX)
        val bayerH = (fitCropH and 1.inv()).coerceIn(2, srcH - bayerY)
        val dstBuf = ByteArray(dstSpan.toInt())
        if (bayerX == 0 && bayerY == 0 && bayerW == srcW && bayerH == srcH) {
            ImageLiveViewBanks.demosaicBayerToUyvy(rawBytes, srcW, srcH, is16Bit, dstBuf, evenW, dstH, dstStrideBytes)
        } else {
            val bpp = if (is16Bit) 2 else 1
            val croppedRaw = ByteArray(bayerW * bayerH * bpp)
            val srcRowBytes = srcW * bpp
            val dstRowBytes = bayerW * bpp
            for (r in 0 until bayerH) {
                System.arraycopy(rawBytes, (bayerY + r) * srcRowBytes + bayerX * bpp, croppedRaw, r * dstRowBytes, dstRowBytes)
            }
            ImageLiveViewBanks.demosaicBayerToUyvy(croppedRaw, bayerW, bayerH, is16Bit, dstBuf, evenW, dstH, dstStrideBytes)
        }

        var writeDone = 0
        while (writeDone < dstBuf.size) {
            val chunk = minOf(DMA_CHUNK_BYTES, dstBuf.size - writeDone)
            val slice = ByteBuffer.wrap(dstBuf, writeDone, chunk)
            memory.write(dstAddr + writeDone.toLong(), slice)
            require(slice.remaining() == 0) { "Incomplete RESZ destination DMA write" }
            writeDone += chunk
        }
    }

    fun armPendingKickOnRestore(currentTick: Long) {
        if (profile != IRQ132_PROFILE || pendingCompletionTick != null || irqAsserted) return
        if ((registerValues[E004_SLOT] and 1L) != 0L &&
            (registerValues[E0C4_SLOT] != 0L || registerValues[E0D8_SLOT] != 0L || registerValues[E0EC_SLOT] != 0L)
        ) {
            registerValues[E10C_SLOT] = registerValues[E10C_SLOT] and 1L.inv()
            pendingCompletionTick = currentTick + COMPLETION_DELAY_TICKS
        }
    }

    private fun observableWord(address: Long, slot: Int): Long {
        val stored = registerValues[slot]
        return when (address) {
            0xfff7e000L -> stored or 1L
            0xfff7e10cL -> statusWithIdleBits(stored).let { base ->
                if (profile == IRQ132_PROFILE) {
                    if (irqAsserted) base or 1L else base and 1L.inv()
                } else base
            }
            else -> stored
        }
    }

    private fun statusWithIdleBits(stored: Long): Long {
        val e100Idle = (registerValues[E100_SLOT] and E100_ENABLE_BIT_28) == 0L
        // Real GFX100S silicon (fuji-spx4-still.c:4393): UniResz0 0xE104 uses BIT(28) (0x10000000),
        // NOT 0xF0000000 (which belongs to UniResz1 0x0E0).
        val e104Idle = (registerValues[E104_SLOT] and E104_ENABLE_BIT_28) == 0L
        var value = stored and (IDLE_BIT_8 or IDLE_BIT_24).inv()
        if (e100Idle) value = value or IDLE_BIT_8
        if (e104Idle) value = value or IDLE_BIT_24
        return value
    }

    fun receipt(): Map<String, Any?> {
        pullDirtyMirrors()
        return linkedMapOf<String, Any?>(
            "profile" to profile,
            "confidence" to "HYPOTHESIS",
            "nonZeroRegisterCount" to registerValues.count { it != 0L },
        ).apply {
            if (profile == IRQ132_PROFILE) {
                put("irqLine", IRQ_LINE)
                put("pendingCompletionTick", pendingCompletionTick)
                put("irqAsserted", irqAsserted)
                put("scaleCount", scaleCount)
            }
        }
    }

    fun snapshot(): Map<String, Any?> {
        pullDirtyMirrors()
        val savedRegisters = linkedMapOf<String, Long>()
        for (i in REGISTER_ADDRESSES.indices) {
            if (registerValues[i] != 0L) {
                savedRegisters["0x%08x".format(REGISTER_ADDRESSES[i])] = registerValues[i]
            }
        }
        return linkedMapOf<String, Any?>(
            "profile" to profile,
            "confidence" to "HYPOTHESIS",
            "registers" to savedRegisters,
        ).apply {
            if (profile == IRQ132_PROFILE) {
                put("pendingCompletionTick", pendingCompletionTick)
                put("irqAsserted", irqAsserted)
                put("scaleCount", scaleCount)
            }
            if (e014Written) {
                put("e014Written", true)
            }
        }
    }

    companion object {
        private val LOGGER = LoggerFactory.getLogger(ImageScalerE000::class.java)
        const val KEY = "imageScalerE000"
        const val PROFILE = "fff7e000-reset-idle-v1"
        const val IRQ132_PROFILE = "fff7e000-irq132-completion-v1"
        val PROFILES = setOf(PROFILE, IRQ132_PROFILE)
        const val REGION = "diagnostic.image-scaler.fff7e000"
        const val BASE = 0xfff7e000L
        const val SIZE = 0x11c
        const val IRQ_LINE = 132
        const val COMPLETION_DELAY_TICKS = 64L
        // 102MP GFX100S in-camera RAW conversion runs full-sensor RESZ passes up to ~277 MB (11648x8736+stride); allow up to 512 MiB.
        private const val MAX_PIXEL_DMA_BYTES = 512L * 1024L * 1024L
        private const val DMA_CHUNK_BYTES = 8 * 1024 * 1024
        private const val FAST_SCALE_PIXEL_THRESHOLD = 4_000_000L
        private const val FAST_SCALE_SRC_BYTES = 16L * 1024L * 1024L
        private const val MAX_SYNTH_SENSOR_BYTES = 1920 * 1080 * 2
        private const val NOMINAL_DURATION_NANOS = 1000L
        private const val NOMINAL_ISO = 100
        private val DEFAULT_LENS = LensParameters("GF63mmF2.8", 63.0, 2.8, 10.0, 0.9, 0.0)

        private const val E100_ENABLE_BIT_28 = 0x10000000L
        private const val E104_ENABLE_BIT_28 = 0x10000000L
        private const val IDLE_BIT_8 = 0x00000100L
        private const val IDLE_BIT_24 = 0x01000000L

        internal const val FMT_YYUV422 = 0
        internal const val FMT_NV12 = 2
        internal const val FMT_Y0L2 = 3

        private val REGISTER_ADDRESSES: LongArray = buildList {
            for (offset in 0x00..0x118 step 4) add(BASE + offset)
        }.toLongArray()

        private val E004_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e004L)
        private val E008_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e008L)
        private val E00C_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e00cL)
        private val E010_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e010L)
        private val E014_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e014L)
        private val E018_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e018L)
        private val E01C_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e01cL)
        private val E020_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e020L)
        private val E0C0_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0c0L)
        private val E0C4_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0c4L)
        private val E0C8_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0c8L)
        private val E0CC_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0ccL)
        private val E0D0_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0d0L)
        private val E0D4_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0d4L)
        private val E0D8_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0d8L)
        private val E0DC_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0dcL)
        private val E0E0_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0e0L)
        private val E0E4_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0e4L)
        private val E0EC_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e0ecL)
        private val E100_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e100L)
        private val E104_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e104L)
        private val E10C_SLOT = Arrays.binarySearch(REGISTER_ADDRESSES, 0xfff7e10cL)

        /**
         * Self-contained Panama FFM binding to our hand-written x86-64 AVX2 ASM UniResz0 kernels
         * (`fuji_isp_scale_nv12_mt`, `fuji_isp_y0l2_to_nv12_mt`, `fuji_isp_downscale_yyuv422_asm_mt`)
         * in `libfuji_isp_simd.so`, with automatic scalar fallback when unavailable/disabled.
         */
        internal object Avx2NativeScaler {
            private val arena = Arena.global()
            private val lock = Any()
            @Volatile private var attempted = false
            @Volatile private var scaleNv12Handle: MethodHandle? = null
            @Volatile private var y0l2ToNv12Handle: MethodHandle? = null

            val isAvailable: Boolean
                get() {
                    if (NativeRuntimeSimdBridge.forceDisabled) return false
                    ensureLoaded()
                    return scaleNv12Handle != null || y0l2ToNv12Handle != null
                }

            private fun ensureLoaded() {
                if (attempted) return
                synchronized(lock) {
                    if (attempted) return
                    attempted = true
                    if (!NativeRuntimeSimdBridge.ensureLoaded()) return
                    val path = NativeRuntimeSimdBridge.discoverLibraryPath() ?: return
                    try {
                        val lib = SymbolLookup.libraryLookup(path, arena)
                        val linker = Linker.nativeLinker()
                        val critical = Linker.Option.critical(true)
                        scaleNv12Handle = lib.find("fuji_isp_scale_nv12_mt").orElse(null)?.let { sym ->
                            linker.downcallHandle(
                                sym,
                                FunctionDescriptor.of(
                                    ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, // src_y
                                    ValueLayout.ADDRESS, // src_uv
                                    ValueLayout.JAVA_INT, // src_w
                                    ValueLayout.JAVA_INT, // src_h
                                    ValueLayout.JAVA_INT, // src_y_stride
                                    ValueLayout.JAVA_INT, // src_uv_stride
                                    ValueLayout.ADDRESS, // dst_y
                                    ValueLayout.ADDRESS, // dst_uv
                                    ValueLayout.JAVA_INT, // dst_w
                                    ValueLayout.JAVA_INT, // dst_h
                                    ValueLayout.JAVA_INT, // dst_y_stride
                                    ValueLayout.JAVA_INT, // dst_uv_stride
                                    ValueLayout.JAVA_INT, // threads
                                ),
                                critical,
                            )
                        }
                        y0l2ToNv12Handle = lib.find("fuji_isp_y0l2_to_nv12_mt").orElse(null)?.let { sym ->
                            linker.downcallHandle(
                                sym,
                                FunctionDescriptor.of(
                                    ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, // src_y0l2
                                    ValueLayout.JAVA_INT, // src_stride
                                    ValueLayout.ADDRESS, // dst_y
                                    ValueLayout.ADDRESS, // dst_uv
                                    ValueLayout.JAVA_INT, // dst_y_stride
                                    ValueLayout.JAVA_INT, // dst_uv_stride
                                    ValueLayout.JAVA_INT, // width
                                    ValueLayout.JAVA_INT, // height
                                    ValueLayout.JAVA_INT, // threads
                                ),
                                critical,
                            )
                        }
                    } catch (_: Throwable) {
                        scaleNv12Handle = null
                        y0l2ToNv12Handle = null
                    }
                }
            }

            fun scaleNv12Direct(
                srcY: MemorySegment, srcUv: MemorySegment,
                srcW: Int, srcH: Int, srcYStride: Int, srcUvStride: Int,
                dstY: MemorySegment, dstUv: MemorySegment,
                dstW: Int, dstH: Int, dstYStride: Int, dstUvStride: Int,
                threads: Int = 0,
            ): Boolean {
                if (NativeRuntimeSimdBridge.forceDisabled) return false
                ensureLoaded()
                val h = scaleNv12Handle ?: return false
                return try {
                    (h.invokeExact(
                        srcY, srcUv, srcW, srcH, srcYStride, srcUvStride,
                        dstY, dstUv, dstW, dstH, dstYStride, dstUvStride, threads,
                    ) as Int) == 0
                } catch (_: Throwable) {
                    false
                }
            }

            fun y0l2ToNv12Direct(
                srcY0l2: MemorySegment, srcStride: Int,
                dstY: MemorySegment, dstUv: MemorySegment,
                dstYStride: Int, dstUvStride: Int,
                width: Int, height: Int, threads: Int = 0,
            ): Boolean {
                if (NativeRuntimeSimdBridge.forceDisabled) return false
                ensureLoaded()
                val h = y0l2ToNv12Handle ?: return false
                return try {
                    (h.invokeExact(
                        srcY0l2, srcStride, dstY, dstUv, dstYStride, dstUvStride, width, height, threads,
                    ) as Int) == 0
                } catch (_: Throwable) {
                    false
                }
            }
        }

        private const val MIRROR_WINDOW_COUNT = 2
        private const val MIRROR_PORT_PREFIX = "discovery.image-scaler.fff7e000.w"
        private val WIN0_WRITABLE_MASK: Long = -1L and ((1L shl 0) or (1L shl E004_SLOT)).inv()
        private val WIN1_WRITABLE_MASK: Long =
            ((1L shl (REGISTER_ADDRESSES.size - 64)) - 1L) and
                ((1L shl (E100_SLOT and 63)) or (1L shl (E104_SLOT and 63)) or (1L shl (E10C_SLOT and 63))).inv()

        private val REGISTER_BY_HEX: Map<String, Int> = REGISTER_ADDRESSES.withIndex()
            .associate { (index, address) -> "0x%08x".format(address) to index }

        fun region(selection: Any): DiscoveryRegion {
            require(selection in PROFILES) { "Unknown $KEY selection: $selection" }
            return DiscoveryRegion(
                id = REGION,
                deviceId = "section4-011fcc68",
                base = BASE,
                length = SIZE,
                strategy = DiscoveryStrategy.IMAGE_SCALER_E000,
                widths = setOf(4),
                alignment = 4,
                littleEndian = true,
                evidence = listOf(
                    "DAT section4 011FCC68..011FDAF8 & caller/ISR 0128F434..01290490 (ch 9 -> GIC IRQ 132): 0xFFF7E000..0xFFF7E118",
                    "HYPOTHESIS $selection: 0xFFF7E000 asserts bit 0 ready; 0xFFF7E10C asserts bit 8 when E100 bit 28 is clear and bit 24 when E104 bits 31:28 are clear; other DAT offsets retain 32-bit words" +
                        if (selection == IRQ132_PROFILE) "; writing 0xFFF7E004 bit 0 after 0xFFF7E0C0..E0F8 setup performs UYVY DMA scale and asserts GIC level IRQ 132 after $COMPLETION_DELAY_TICKS ticks, cleared on 0xFFF7E10C write-1" else "",
                ),
            )
        }

        fun validRegion(region: DiscoveryRegion): Boolean =
            region.id == REGION && region.base == BASE && region.length == SIZE &&
                region.widths == setOf(4) && region.alignment == 4 && region.littleEndian &&
                region.prohibited.isEmpty() &&
                region.initial == null && region.samples == null && region.fixedValue == null &&
                region.retainedDiagnostic == null

        fun restore(
            raw: Any?,
            targetProfile: String = PROFILE,
            allowPromotion: Boolean = false,
        ): ImageScalerE000 {
            val map = raw as? Map<*, *> ?: throw IllegalArgumentException("Missing $KEY snapshot state")
            val savedProfile = map["profile"] as? String ?: throw IllegalArgumentException("Invalid $KEY profile")
            require(savedProfile in PROFILES && map["confidence"] == "HYPOTHESIS") {
                "Invalid $KEY snapshot header"
            }
            require(savedProfile == targetProfile || (allowPromotion && savedProfile == PROFILE && targetProfile == IRQ132_PROFILE)) {
                "Incompatible $KEY profile: saved=$savedProfile target=$targetProfile"
            }
            val expectedKeys = if (savedProfile == IRQ132_PROFILE) {
                setOf("profile", "confidence", "registers", "pendingCompletionTick", "irqAsserted", "scaleCount")
            } else {
                setOf("profile", "confidence", "registers")
            }
            require(map.keys == expectedKeys || map.keys == expectedKeys + "e014Written") { "Invalid $KEY snapshot keys" }
            val rawRegs = map["registers"] as? Map<*, *> ?: throw IllegalArgumentException("Invalid $KEY registers")
            val restored = LongArray(REGISTER_ADDRESSES.size)
            for ((k, v) in rawRegs) {
                val key = k as? String ?: throw IllegalArgumentException("Invalid $KEY register key")
                val slot = REGISTER_BY_HEX[key] ?: throw IllegalArgumentException("Unknown $KEY register: $key")
                require(v is Int || v is Long) { "Invalid $KEY register value for $key" }
                val value = (v as Number).toLong()
                require(value in 1L..0xffffffffL) { "Out-of-range $KEY register value for $key" }
                restored[slot] = value
            }
            val pendingTick = if (savedProfile == IRQ132_PROFILE) {
                map["pendingCompletionTick"]?.let { rawTick ->
                    require(rawTick is Int || rawTick is Long) { "Invalid $KEY pendingCompletionTick" }
                    (rawTick as Number).toLong().also { require(it >= 0L) }
                }
            } else null
            val asserted = if (savedProfile == IRQ132_PROFILE) {
                map["irqAsserted"] as? Boolean ?: throw IllegalArgumentException("Invalid $KEY irqAsserted")
            } else false
            val restoredScaleCount = if (savedProfile == IRQ132_PROFILE) {
                val rawCount = map["scaleCount"]
                require(rawCount is Int || rawCount is Long) { "Invalid $KEY scaleCount" }
                (rawCount as Number).toLong().also { require(it >= 0L) }
            } else 0L
            val restoredE014Written = if ("e014Written" in map) {
                (map["e014Written"] as? Boolean ?: throw IllegalArgumentException("Invalid $KEY e014Written")) ||
                    restored[E014_SLOT] != 0L
            } else {
                restored[E014_SLOT] != 0L
            }
            return ImageScalerE000(restored, targetProfile, pendingTick, asserted, restoredE014Written, restoredScaleCount)
        }
    }
}

/**
 * Normalizes DAT-proven GFX100S 2.13 Milbeaut Playback black margin fill words
 * (`0x00000000`, `0x80800000` LE = `[00 00 80 80]`, `0x00008080` LE = `[80 80 00 00]`)
 * in-place to canonical BT.601 packed UYVY neutral black (`[80 00 80 00]`) before
 * bilinear/nearest scaling or decimation, preventing U=0 / Y1=0x80 interpolation into
 * olive-green vertical stripes during Playback 9/100-frame grid transitions (BUG-V3-8-4).
 */
private val INT_LE_ARRAY_HANDLE: VarHandle = MethodHandles.byteArrayViewVarHandle(IntArray::class.java, ByteOrder.LITTLE_ENDIAN)
private val LONG_LE_ARRAY_HANDLE: VarHandle = MethodHandles.byteArrayViewVarHandle(LongArray::class.java, ByteOrder.LITTLE_ENDIAN)

internal fun normalizeMilbeautBlackMarginWords(buf: ByteArray, length: Int = buf.size, yyuv422: Boolean = true) {
    var i = 0
    val limit = length and 3.inv()
    if (yyuv422) {
        while (i < limit) {
            val w = INT_LE_ARRAY_HANDLE.get(buf, i) as Int
            if (w == 0 || w == 0x0000_8080) {
                INT_LE_ARRAY_HANDLE.set(buf, i, 0x8080_0000u.toInt())
            }
            i += 4
        }
    } else {
        while (i < limit) {
            val w = INT_LE_ARRAY_HANDLE.get(buf, i) as Int
            if (w == 0 || w == 0x8080_0000u.toInt() || w == 0x0000_8080) {
                INT_LE_ARRAY_HANDLE.set(buf, i, 0x0080_0080)
            }
            i += 4
        }
    }
}
