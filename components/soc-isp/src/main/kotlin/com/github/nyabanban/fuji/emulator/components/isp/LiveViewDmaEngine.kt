package com.github.nyabanban.fuji.emulator.components.isp

import com.github.nyabanban.fuji.emulator.api.AsyncPipelineFences
import com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.api.Exposure
import com.github.nyabanban.fuji.emulator.api.IspStillReadout
import com.github.nyabanban.fuji.emulator.api.LensParameters
import com.github.nyabanban.fuji.emulator.api.LiveViewIspFusionRequest
import com.github.nyabanban.fuji.emulator.api.LiveViewIspStatsRequest
import com.github.nyabanban.fuji.emulator.api.PipelineStage
import com.github.nyabanban.fuji.emulator.api.PipelineStageProbe
import com.github.nyabanban.fuji.emulator.api.SensorPort
import com.github.nyabanban.fuji.emulator.api.cmos.CmosDefectInjector
import com.github.nyabanban.fuji.emulator.api.cmos.CmosDefectPort
import java.lang.foreign.Arena
import java.lang.foreign.FunctionDescriptor
import java.lang.foreign.Linker
import java.lang.foreign.MemorySegment
import java.lang.foreign.SymbolLookup
import java.lang.foreign.ValueLayout
import java.lang.invoke.MethodHandle
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Path
import java.util.Arrays
import kotlin.math.pow
import kotlin.math.roundToInt

/**
 * Live-view CMOS Bayer-to-YUV DMA engine for `0xFFF72000` (LV Ch0) and `0xFFF73000` (LV Ch1).
 *
 * Supports both:
 * - **2-plane semi-planar `Y + UV`** (real-silicon `DAT` layout: Plane 0 Y at `+0xC0/+0xC4`,
 *   Plane 1 interleaved UV at `+0xC8/+0xCC`, stride at `+0xD0`; NV16 4:2:2 by default, or
 *   NV12 4:2:0 when `+0xD4[21:20] == 1`) whenever Plane 1 UV base (`+0xC8/+0xCC`) is non-zero.
 * - **1-plane packed BT.601 `UYVY`** whenever Plane 1 UV base is zero (preserving 100% backward
 *   compatibility with existing stock-firmware live-view scanout paths).
 */
internal class LiveViewDmaEngine {
    // Successive RECC_S Bayer strips belong to the same physical sensor exposure.
    private var stillBayerSource: ByteArray? = null
    private var stillBayerBytes = 0
    private var stillBayerBase = -1L
    private var stillBayerNextRow = 0

    private val movieTiles = ReccMovieTiles()
    private var movieRaster = ByteArray(0)
    private val movieRasterPool = Array(2) { ByteArray(0) }
    private var movieRasterPoolCursor = 0
    private var movieRasterActivePoolIdx = -1
    private val movieRasterInFlightTicket = LongArray(2)
    private var movieRasterSource = ByteArray(0)
    private var movieRasterStride = DEFAULT_SENSOR_WIDTH * 2
    private var movieRasterIsYyuv422 = false
    private var movieRasterPinnedSlot: CachedYuvSlot? = null
    private var movieRasterBase = -1L
    private var movieNextRow = -1
    private var movieFrameHeight = 0
    private var movieActiveWidth = 0
    private var movieTopRows = 0
    private var directMovieRamAddr = -1L
    private var directMovieRamSpan = 0L
    private var directMovieRamStride = 0
    private var directMovieRamYyuv422 = false
    private var directMovieRamRawGen = -1L
    private var directMovieRamGainSig = 0L
    private var directMovieRamFusedKey = -1L
    private var directMovieRamSensor: SensorPort? = null
    private var movieRasterDirectMemory: DirectGuestRamPort? = null
    private var movieRasterDirectAddr = -1L
    private var movieRasterDirectSpan = 0L
    private var movieDirectSrcInFlightMemory: DirectGuestRamPort? = null
    private var movieDirectSrcInFlightAddr = -1L
    private var movieDirectSrcInFlightSpan = 0L
    private var movieDirectSrcInFlightTicket = 0L

    internal var asyncDirectEnabled: Boolean = false
    private val asyncHistYrgbScratch = IntArray(1024)
    private var asyncCroppedRawA: ByteArray? = null
    private var asyncCroppedRawB: ByteArray? = null
    private var asyncCroppedRawToggle: Boolean = false
    @Volatile
    private var asyncCroppedBusyA: Boolean = false
    @Volatile
    private var asyncCroppedBusyB: Boolean = false

    private class DirectRamCacheRecord {
        var memory: DirectGuestRamPort? = null
        var addr: Long = -1L
        var uvAddr: Long = -1L
        var stride: Int = 0
        var span: Long = 0L
        var uvSpan: Long = 0L
        var rawGeneration: Long = -1L
        var gainSignature: Long = 0L
        var srcW: Int = 0
        var srcH: Int = 0
        var is16Bit: Boolean = false
        var dstW: Int = 0
        var dstH: Int = 0
        var isSemiPlanar: Boolean = false
        var isNv12: Boolean = false
        var isYyuv422: Boolean = false
        var peakingCacheKey: Long = 0L
        var cropCacheKey: Long = 0L
        var lastUsedSeq: Long = 0L
        var spot0: Long = 0L
        var spot1: Long = 0L
        var spot2: Long = 0L
        var spot3: Long = 0L
        var uvSpot0: Long = 0L
        var uvSpot1: Long = 0L
        @Volatile
        var spotsCaptured: Boolean = false

        fun clear() {
            memory = null
            addr = -1L
            uvAddr = -1L
            rawGeneration = -1L
            lastUsedSeq = 0L
            spotsCaptured = false
        }
    }

    private val directRamCacheSlots = Array(DIRECT_RAM_CACHE_SLOTS) { DirectRamCacheRecord() }
    private var directRamAccessSeq: Long = 0L

    private fun clearAllDirectRamCache() {
        for (c in directRamCacheSlots) c.clear()
    }

    private fun captureDirectRamSpots(c: DirectRamCacheRecord, seg: MemorySegment, rowBytes: Int, stride: Int, height: Int) {
        if (rowBytes < 8 || height <= 0) {
            c.spot0 = 0L; c.spot1 = 0L; c.spot2 = 0L; c.spot3 = 0L
            return
        }
        val layout = ValueLayout.JAVA_LONG_UNALIGNED
        val r1 = height ushr 2
        val r2 = height ushr 1
        val r3 = height - 1
        val cMid = ((rowBytes - 8) ushr 1).coerceAtLeast(0)
        val cEnd = rowBytes - 8
        c.spot0 = seg.get(layout, 0L)
        c.spot1 = seg.get(layout, r1.toLong() * stride.toLong() + cMid.toLong())
        c.spot2 = seg.get(layout, r2.toLong() * stride.toLong() + cMid.toLong())
        c.spot3 = seg.get(layout, r3.toLong() * stride.toLong() + cEnd.toLong())
    }

    private fun verifyDirectRamSpots(c: DirectRamCacheRecord, seg: MemorySegment, rowBytes: Int, stride: Int, height: Int): Boolean {
        if (rowBytes < 8 || height <= 0) return false
        val layout = ValueLayout.JAVA_LONG_UNALIGNED
        val r1 = height ushr 2
        val r2 = height ushr 1
        val r3 = height - 1
        val cMid = ((rowBytes - 8) ushr 1).coerceAtLeast(0)
        val cEnd = rowBytes - 8
        return seg.get(layout, 0L) == c.spot0 &&
            seg.get(layout, r1.toLong() * stride.toLong() + cMid.toLong()) == c.spot1 &&
            seg.get(layout, r2.toLong() * stride.toLong() + cMid.toLong()) == c.spot2 &&
            seg.get(layout, r3.toLong() * stride.toLong() + cEnd.toLong()) == c.spot3
    }

    private fun captureDirectRamUvSpots(c: DirectRamCacheRecord, uvSeg: MemorySegment, rowBytes: Int, stride: Int, uvHeight: Int) {
        if (rowBytes < 8 || uvHeight <= 0) {
            c.uvSpot0 = 0L; c.uvSpot1 = 0L
            return
        }
        val layout = ValueLayout.JAVA_LONG_UNALIGNED
        c.uvSpot0 = uvSeg.get(layout, 0L)
        c.uvSpot1 = uvSeg.get(layout, (uvHeight - 1).toLong() * stride.toLong() + (rowBytes - 8).toLong())
    }

    private fun verifyDirectRamUvSpots(c: DirectRamCacheRecord, uvSeg: MemorySegment, rowBytes: Int, stride: Int, uvHeight: Int): Boolean {
        if (rowBytes < 8 || uvHeight <= 0) return false
        val layout = ValueLayout.JAVA_LONG_UNALIGNED
        return uvSeg.get(layout, 0L) == c.uvSpot0 &&
            uvSeg.get(layout, (uvHeight - 1).toLong() * stride.toLong() + (rowBytes - 8).toLong()) == c.uvSpot1
    }

    private fun selectDirectRamSlotByAddr(memory: DirectGuestRamPort, addr: Long, uvAddr: Long = -1L): DirectRamCacheRecord {
        var best = directRamCacheSlots[0]
        for (c in directRamCacheSlots) {
            if (c.addr < 0L) return c
            if (c.memory === memory && c.addr == addr && c.uvAddr == uvAddr) return c
            if (c.lastUsedSeq < best.lastUsedSeq) best = c
        }
        return best
    }

    private fun invalidateDirectRamCacheIfOverlapping(memory: DirectGuestRamPort, writeAddr: Long, writeSpan: Long) {
        val writeEnd = writeAddr + writeSpan
        for (c in directRamCacheSlots) {
            if (c.memory !== memory || c.addr < 0L) continue
            val overlapsMain = writeAddr < c.addr + c.span && writeEnd > c.addr
            val overlapsUv = c.isSemiPlanar && c.uvAddr >= 0L && writeAddr < c.uvAddr + c.uvSpan && writeEnd > c.uvAddr
            if (overlapsMain || overlapsUv) {
                c.clear()
            }
        }
    }

    private fun acquireMovieRasterPoolSlot(requiredBytes: Int): Pair<Int, ByteArray> {
        val idx = movieRasterPoolCursor
        movieRasterPoolCursor = idx xor 1
        AsyncPipelineFences.awaitIspTicket(movieRasterInFlightTicket[idx])
        val buf = movieRasterPool[idx].takeIf { it.size >= requiredBytes }
            ?: ByteArray(requiredBytes).also { movieRasterPool[idx] = it }
        movieRasterActivePoolIdx = idx
        return idx to buf
    }

    private fun preserveActiveDirectMovieSourceIfOverlapping(memory: DirectGuestRamPort, writeAddr: Long, writeSpan: Long) {
        val writeEnd = writeAddr + writeSpan
        val inFlightAddr = movieDirectSrcInFlightAddr
        if (inFlightAddr >= 0L && movieDirectSrcInFlightMemory === memory &&
            writeAddr < inFlightAddr + movieDirectSrcInFlightSpan && writeEnd > inFlightAddr
        ) {
            AsyncPipelineFences.awaitIspTicket(movieDirectSrcInFlightTicket)
            movieDirectSrcInFlightAddr = -1L
            movieDirectSrcInFlightMemory = null
        }
        val mAddr = movieRasterDirectAddr
        if (mAddr < 0L || movieRasterDirectMemory !== memory) return
        val mSpan = movieRasterDirectSpan
        if (writeAddr < mAddr + mSpan && writeEnd > mAddr) {
            AsyncPipelineFences.awaitIspTicket(movieDirectSrcInFlightTicket)
            val seg = memory.sliceDirect(mAddr, mSpan, write = false)
            if (seg != null && mSpan <= Int.MAX_VALUE.toLong()) {
                val len = mSpan.toInt()
                val (_, copyTarget) = if (asyncDirectEnabled) acquireMovieRasterPoolSlot(len) else (-1 to (
                    if (movieRaster.size < len) ByteArray(len).also { movieRaster = it } else movieRaster
                ))
                MemorySegment.copy(seg, ValueLayout.JAVA_BYTE, 0L, copyTarget, 0, len)
                movieRasterSource = copyTarget
            }
            movieRasterDirectAddr = -1L
            movieRasterDirectMemory = null
        }
    }

    private fun findReusableMovieSlot(
        tick: Long,
        sensor: SensorPort,
        lens: LensParameters?,
        exposure: ExposureParams,
        colorPipeline: IspColorPipeline,
    ): CachedYuvSlot? {
        val gainSig = exposure.gainSignature xor colorPipeline.signature
        val fullCropKey = resolveCropRect(
            DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT,
            DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT,
            CropZoom.FULL_FRAME,
        ).cacheKey
        val effDuration = exposure.durationNanos.coerceAtLeast(1L)
        val effIso = exposure.iso.coerceAtLeast(1)
        val effLens = lens ?: DEFAULT_LENS
        val fusedExposure = Exposure(tick, effDuration, effIso, effLens)
        val fusedKey = sensor.fusedFrameStateKey(fusedExposure)
        if (fusedKey >= 0L) {
            for (slot in yuvSlots) {
                if (
                    slot.fusedStateKey == fusedKey &&
                    slot.gainSignature == gainSig &&
                    slot.dstW == DEFAULT_SENSOR_WIDTH &&
                    slot.dstH == DEFAULT_SENSOR_HEIGHT &&
                    !slot.isSemiPlanar &&
                    slot.peakingCacheKey == MfAssistPeakingFilter.DISABLED.cacheKey &&
                    slot.cropCacheKey == fullCropKey &&
                    slot.stride >= DEFAULT_SENSOR_WIDTH * 2
                ) {
                    val minBytes = (DEFAULT_SENSOR_HEIGHT - 1) * slot.stride + DEFAULT_SENSOR_WIDTH * 2
                    val y = slot.yuvBytes ?: continue
                    if (y.size >= minBytes) {
                        slot.lastUsedSeq = ++slotAccessSeq
                        cacheHits++
                        return slot
                    }
                }
            }
        }
        if (
            cachedRawSensor === sensor &&
            cachedRawBytes != null &&
            cachedRawSrcW == DEFAULT_SENSOR_WIDTH &&
            cachedRawSrcH == DEFAULT_SENSOR_HEIGHT &&
            effDuration == lastExposedDurationNanos &&
            effIso == lastExposedIso &&
            effLens == lastExposedLens
        ) {
            val sensorGen = sensor.currentFrameGeneration()
            if (tick == lastExposedTick || (sensorGen >= 0L && sensorGen == cachedSensorGen)) {
                for (slot in yuvSlots) {
                    if (
                        slot.rawGeneration == rawGeneration &&
                        slot.gainSignature == gainSig &&
                        slot.srcW == cachedRawSrcW &&
                        slot.srcH == cachedRawSrcH &&
                        slot.is16Bit == cachedRawIs16Bit &&
                        slot.dstW == DEFAULT_SENSOR_WIDTH &&
                        slot.dstH == DEFAULT_SENSOR_HEIGHT &&
                        !slot.isSemiPlanar &&
                        slot.peakingCacheKey == MfAssistPeakingFilter.DISABLED.cacheKey &&
                        slot.cropCacheKey == fullCropKey &&
                        slot.stride >= DEFAULT_SENSOR_WIDTH * 2
                    ) {
                        val minBytes = (DEFAULT_SENSOR_HEIGHT - 1) * slot.stride + DEFAULT_SENSOR_WIDTH * 2
                        val y = slot.yuvBytes ?: continue
                        if (y.size >= minBytes) {
                            slot.lastUsedSeq = ++slotAccessSeq
                            cacheHits++
                            return slot
                        }
                    }
                }
            }
        }
        return null
    }

    fun renderMovieTileStrip(
        tick: Long, base: Long, width: Int, frameHeight: Int, firstRow: Int, rows: Int, stride: Int,
        sensor: SensorPort?, memory: DmaMemory?, lens: LensParameters?, exposure: ExposureParams,
        colorPipeline: IspColorPipeline,
    ): Boolean {
        if (sensor == null || memory == null) return false
        val continuing = firstRow > 0 && movieRasterBase == base && movieNextRow == firstRow
        val projectionHeight = if (firstRow == 0 && movieActiveWidth == width && movieTopRows == rows) {
            movieFrameHeight
        } else frameHeight
        if (!continuing) {
            movieRasterPinnedSlot = null
            movieRasterDirectAddr = -1L
            movieRasterDirectMemory = null
            movieRasterActivePoolIdx = -1
            // Reuse the 1024x576 packed 4:2:2 (YYUV422 or UYVY422) frame already rendered by LiveView
            // for this exact sensor/GPU frame so Movie Recording never double-dispatches Vulkan GPU
            // Optics+ISP or CPU demosaic + 1.18 MB buffer copies at 60fps.
            val shared = findReusableMovieSlot(tick, sensor, lens, exposure, colorPipeline)
            if (shared != null) {
                val sharedBytes = checkNotNull(shared.yuvBytes)
                val sharedBytesNeeded = (DEFAULT_SENSOR_HEIGHT - 1) * shared.stride + DEFAULT_SENSOR_WIDTH * 2
                if (asyncDirectEnabled) {
                    val (_, poolBuf) = acquireMovieRasterPoolSlot(sharedBytesNeeded)
                    System.arraycopy(sharedBytes, 0, poolBuf, 0, sharedBytesNeeded)
                    movieRasterSource = poolBuf
                    movieRasterPinnedSlot = null
                } else {
                    movieRasterSource = sharedBytes
                    movieRasterPinnedSlot = shared
                }
                movieRasterStride = shared.stride
                movieRasterIsYyuv422 = shared.isYyuv422
            } else if (tryResolveDirectMovieRamFrame(tick, sensor, memory, lens, exposure, colorPipeline)) {
                movieRasterPinnedSlot = null
            } else {
                val sourceBytes = DEFAULT_SENSOR_WIDTH * DEFAULT_SENSOR_HEIGHT * 2
                var pinnedSlot: CachedYuvSlot? = null
                var directBuf: ByteArray? = null
                // The sensor's native live raster is 1024 x 576. Use the same GPU exposure, lens and
                // color transform as LV, and keep this exposure across the firmware's strip requests.
                val produced = pumpPackedUyvy(tick, base, DEFAULT_SENSOR_WIDTH * 2L,
                    DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, sensor, memory, lens,
                    MfAssistPeakingFilter.DISABLED, exposure, null, colorPipeline) { packed ->
                    if (asyncDirectEnabled) {
                        val (_, poolBuf) = acquireMovieRasterPoolSlot(sourceBytes)
                        packed.copyInto(poolBuf, endIndex = sourceBytes)
                        directBuf = poolBuf
                    } else {
                        val owner = yuvSlots.firstOrNull { it.yuvBytes === packed }
                        if (owner != null) {
                            pinnedSlot = owner
                            directBuf = packed
                        } else {
                            if (movieRaster.size != sourceBytes) movieRaster = ByteArray(sourceBytes)
                            packed.copyInto(movieRaster, endIndex = sourceBytes)
                            directBuf = movieRaster
                        }
                    }
                }
                if (!produced || directBuf == null) {
                    movieRasterBase = -1L
                    movieRasterPinnedSlot = null
                    return false
                }
                movieRasterSource = directBuf
                movieRasterStride = DEFAULT_SENSOR_WIDTH * 2
                movieRasterIsYyuv422 = false
                movieRasterPinnedSlot = pinnedSlot
            }
        }
        val directSrcSeg = if (movieRasterDirectAddr >= 0L) {
            movieRasterDirectMemory?.sliceDirect(movieRasterDirectAddr, movieRasterDirectSpan, write = false)
        } else {
            null
        }
        fun writeStrip(stripFirstRow: Int, stripRows: Int, extendBottom: Boolean): Boolean {
            if (width !in 2..16384 || width % 2 != 0 || stripFirstRow < 0 || stripFirstRow % 2 != 0 ||
                projectionHeight !in 2..16384 || stripRows !in 1..projectionHeight ||
                stripFirstRow > projectionHeight - stripRows || stride !in width * 4..0x3ffff ||
                (extendBottom && stripFirstRow + stripRows != projectionHeight)
            ) {
                return false
            }
            val outputRows = if (extendBottom) ((projectionHeight + 15) and -16) - stripFirstRow else stripRows
            val rowSize = width * 4
            val start = base + (stripFirstRow / 2L) * stride
            val span = ((outputRows - 1L) / 2) * stride + rowSize
            if (base <= 0L || start !in 0L..(1L shl 34) - span) return false
            val direct = memory as? DirectGuestRamPort
            val directDst = if (asyncDirectEnabled && direct != null && NativeIspSimdBridge.isPackReccMovieStripAvailable) {
                try {
                    memory.check(start, span, true)
                } catch (_: IllegalArgumentException) {
                    return false
                }
                direct.sliceDirect(start, span, write = true)
            } else null
            val ispWorker = if (directDst != null) AsyncPipelineFences.ispThread() else null
            val requiredSrc = (DEFAULT_SENSOR_HEIGHT - 1L) * movieRasterStride.toLong() + DEFAULT_SENSOR_WIDTH * 2L
            val srcReadyForAsync = if (directSrcSeg != null) {
                directSrcSeg.isAccessibleBy(ispWorker) && directSrcSeg.byteSize() >= requiredSrc
            } else {
                movieRasterSource.size.toLong() >= requiredSrc
            }
            if (direct != null && directDst != null && ispWorker != null &&
                directDst.isAccessibleBy(ispWorker) && srcReadyForAsync
            ) {
                val overlapScalerTicket = AsyncPipelineFences.overlappingScalerE000Ticket(start, span)
                val capDirectSrc = directSrcSeg
                val capSourceBytes = movieRasterSource
                val capSrcStride = movieRasterStride
                val capYyuv = movieRasterIsYyuv422
                direct.notifyDirectWrite(start, span)
                val ticket = AsyncPipelineFences.submitIspWithTicket {
                    if (overlapScalerTicket > 0L) AsyncPipelineFences.awaitScalerE000Ticket(overlapScalerTicket)
                    val srcSeg = capDirectSrc ?: MemorySegment.ofArray(capSourceBytes)
                    val ok = movieTiles.writeDirectPreSliced(
                        directDst = directDst,
                        width = width,
                        frameHeight = projectionHeight,
                        firstRow = stripFirstRow,
                        rows = stripRows,
                        stride = stride,
                        source = srcSeg,
                        sourceW = DEFAULT_SENSOR_WIDTH,
                        sourceH = DEFAULT_SENSOR_HEIGHT,
                        extendBottom = extendBottom,
                        sourceStride = capSrcStride,
                        sourceIsYyuv422 = capYyuv,
                    )
                    check(ok) { "Async RECC movie tile strip write failed" }
                }
                if (capDirectSrc != null) {
                    movieDirectSrcInFlightMemory = movieRasterDirectMemory
                    movieDirectSrcInFlightAddr = movieRasterDirectAddr
                    movieDirectSrcInFlightSpan = movieRasterDirectSpan
                    movieDirectSrcInFlightTicket = ticket
                } else if (movieRasterActivePoolIdx >= 0) {
                    movieRasterInFlightTicket[movieRasterActivePoolIdx] = ticket
                }
                return true
            }
            AsyncPipelineFences.awaitIsp()
            AsyncPipelineFences.awaitScalerE000IfOverlapping(start, span)
            return if (directSrcSeg != null) {
                movieTiles.writeDirect(
                    memory, base, width, projectionHeight, stripFirstRow, stripRows, stride,
                    directSrcSeg, DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, extendBottom = extendBottom,
                    sourceStride = movieRasterStride, sourceIsYyuv422 = movieRasterIsYyuv422,
                )
            } else {
                movieTiles.write(
                    memory, base, width, projectionHeight, stripFirstRow, stripRows, stride,
                    movieRasterSource, DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, extendBottom = extendBottom,
                    sourceStride = movieRasterStride, sourceIsYyuv422 = movieRasterIsYyuv422,
                )
            }
        }
        // The lower strip establishes the active height. Correct the initial upper strip
        // when a new mode has a different split, before raising the lower strip's IRQ.
        if (continuing && movieFrameHeight != projectionHeight && !writeStrip(0, firstRow, false)) return false
        if (firstRow == 0) movieTopRows = rows
        movieRasterBase = base
        movieNextRow = firstRow + rows
        movieActiveWidth = width
        movieFrameHeight = projectionHeight
        val ok = writeStrip(firstRow, rows, extendBottom = firstRow > 0)
        if (firstRow > 0) {
            movieRasterPinnedSlot = null
            movieRasterDirectAddr = -1L
            movieRasterDirectMemory = null
            movieRasterActivePoolIdx = -1
        }
        return ok
    }

    private fun tryResolveDirectMovieRamFrame(
        tick: Long,
        sensor: SensorPort,
        memory: DmaMemory,
        lens: LensParameters?,
        exposure: ExposureParams,
        colorPipeline: IspColorPipeline,
    ): Boolean {
        val ramAddr = directMovieRamAddr
        if (ramAddr < 0L || directMovieRamSensor !== sensor) return false
        val direct = memory as? DirectGuestRamPort ?: return false
        val gainSig = exposure.gainSignature xor colorPipeline.signature
        if (gainSig != directMovieRamGainSig) return false
        val effDuration = exposure.durationNanos.coerceAtLeast(1L)
        val effIso = exposure.iso.coerceAtLeast(1)
        val effLens = lens ?: DEFAULT_LENS
        val fusedKey = sensor.fusedFrameStateKey(Exposure(tick, effDuration, effIso, effLens))
        val matchesFused = fusedKey >= 0L && fusedKey == directMovieRamFusedKey
        val matchesRaw = !matchesFused &&
            cachedRawSensor === sensor &&
            cachedRawSrcW == DEFAULT_SENSOR_WIDTH &&
            cachedRawSrcH == DEFAULT_SENSOR_HEIGHT &&
            effDuration == lastExposedDurationNanos &&
            effIso == lastExposedIso &&
            effLens == lastExposedLens &&
            directMovieRamRawGen == rawGeneration &&
            (tick == lastExposedTick || (sensor.currentFrameGeneration().let { it >= 0L && it == cachedSensorGen }))
        if (!matchesFused && !matchesRaw) return false
        val span = directMovieRamSpan
        if (span <= 0L || span > Int.MAX_VALUE.toLong()) return false
        if (direct.sliceDirect(ramAddr, span, write = false) == null) return false
        movieRasterDirectMemory = direct
        movieRasterDirectAddr = ramAddr
        movieRasterDirectSpan = span
        movieRasterStride = directMovieRamStride
        movieRasterIsYyuv422 = directMovieRamYyuv422
        cacheHits++
        return true
    }

    fun invalidateStillBayerExposure() {
        movieRasterBase = -1L
        movieRasterPinnedSlot = null
        movieActiveWidth = 0
        directMovieRamAddr = -1L
        movieRasterDirectAddr = -1L
        movieRasterDirectMemory = null
        clearAllDirectRamCache()
        stillBayerBase = -1L
    }

    fun renderStillBayerStrip(
        tick: Long,
        base: Long,
        width: Int,
        frameHeight: Int,
        firstRow: Int,
        rows: Int,
        stride: Int,
        bits: Int,
        sensor: SensorPort?,
        memory: DmaMemory?,
        lens: LensParameters?,
        exposure: ExposureParams,
        readout: IspStillReadout? = null,
    ): Boolean {
        if (sensor == null || memory == null || bits !in 8..16 || base == 0L ||
            width !in 2..16384 || width % 2 != 0 || frameHeight !in 2..16384 ||
            firstRow < 0 || rows !in 1..frameHeight || firstRow > frameHeight - rows ||
            stride !in width * 2..0x3ffff) return false
        AsyncPipelineFences.awaitIsp()
        val start = base + firstRow.toLong() * stride
        val span = (rows - 1L) * stride + width * 2L
        if (start !in 0..(1L shl 34) - span) return false
        try {
            memory.check(start, span, true)
        } catch (_: IllegalArgumentException) {
            return false
        }

        val pixels = DEFAULT_SENSOR_WIDTH * DEFAULT_SENSOR_HEIGHT
        val source = stillBayerSource ?: ByteArray(pixels * 2).also { stillBayerSource = it }
        if (firstRow == 0 || stillBayerBase != base || firstRow != stillBayerNextRow) {
            stillBayerBytes = try {
                val destination = ByteBuffer.wrap(source).order(ByteOrder.LITTLE_ENDIAN)
                readout?.copyBayerTo(destination) ?: sensor.exposeStill(
                    Exposure(tick, exposure.durationNanos, exposure.iso, lens ?: DEFAULT_LENS),
                    destination,
                )
            } catch (_: IllegalStateException) {
                stillBayerBase = -1L
                return false
            }
        }
        if (stillBayerBytes != pixels * 2 && stillBayerBytes != pixels) {
            stillBayerBase = -1L
            return false
        }
        stillBayerBase = base
        stillBayerNextRow = firstRow + rows
        val crop = computeStillCrop(DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, width, frameHeight, 1.0)
        val defectModel = (sensor as? CmosDefectPort)
            ?.takeIf { it.cmosDefectEnabled }
            ?.activeDefectModel()
            ?.takeIf { !it.isEmpty }
        val fullResDefectModel = if (defectModel != null &&
            (defectModel.sensorWidth != DEFAULT_SENSOR_WIDTH || defectModel.sensorHeight != DEFAULT_SENSOR_HEIGHT)
        ) {
            defectModel
        } else {
            null
        }
        // Real GFX100S 102MP RAW envelope (11808x8754, active width 11664) leaves row 0 and
        // bottom padding rows 8750..8753 zeroed (verified against real GFX100S DSCF4081.RAF).
        val isFullResGfx100sEnvelope = width == 11664 && frameHeight >= 8750
        val effectiveRows = if (isFullResGfx100sEnvelope && firstRow + rows > 8750) {
            (8750 - firstRow).coerceAtLeast(0)
        } else {
            rows
        }
        val zeroTailRows = rows - effectiveRows
        val zeroHeadRow = isFullResGfx100sEnvelope && firstRow == 0

        // S1 fast path: write directly to DirectGuestRamPort with MT AVX-512/AVX2 + NT streaming stores
        if (fullResDefectModel == null && memory is DirectGuestRamPort && allowNativeSimd && NativeIspSimdBridge.isStillUpscaleAvailable) {
            val directDst = memory.sliceDirect(start, span, write = true)
            if (directDst != null && (effectiveRows == 0 || NativeIspSimdBridge.upscaleBayerStripMt(
                    src = source,
                    srcW = DEFAULT_SENSOR_WIDTH,
                    srcH = DEFAULT_SENSOR_HEIGHT,
                    is16Bit = (stillBayerBytes == pixels * 2),
                    cropX = crop[0],
                    cropY = crop[1],
                    cropW = crop[2],
                    cropH = crop[3],
                    dst = directDst,
                    dstW = width,
                    frameH = frameHeight,
                    firstRow = firstRow,
                    rows = effectiveRows,
                    dstStride = stride,
                    dstBits = bits,
                ))
            ) {
                if (zeroHeadRow) {
                    directDst.asSlice(0L, width.toLong() * 2L).fill(0)
                }
                if (zeroTailRows > 0) {
                    for (r in 0 until zeroTailRows) {
                        val rowOff = (effectiveRows + r).toLong() * stride.toLong()
                        directDst.asSlice(rowOff, width.toLong() * 2L).fill(0)
                    }
                }
                memory.notifyDirectWrite(start, span)
                return true
            }
        }
        // Scale the four Bayer phases independently. Copying the nearest individual pixel
        // would turn red samples into green or blue at alternating destination coordinates.
        val sourceX = IntArray(width) { x -> crop[0] + ((x / 2 * crop[2] / width) * 2) + x % 2 }
        val rowBytes = width * 2
        val rowCache = Array(2) { ByteArray(rowBytes) }
        val cachedY = intArrayOf(-1, -1)
        val stripRows = minOf(rows, 32)
        val strip = ByteArray(stride * (stripRows - 1) + rowBytes)
        for (offset in 0 until rows step stripRows) {
            val count = minOf(stripRows, rows - offset)
            for (j in 0 until count) {
                val y = firstRow + offset + j
                if (isFullResGfx100sEnvelope && (y == 0 || y >= 8750)) {
                    strip.fill(0, j * stride, j * stride + rowBytes)
                    continue
                }
                val parity = y and 1
                val sy = crop[1] + (y / 2 * crop[3] / frameHeight) * 2 + parity
                val row = rowCache[parity]
                if (cachedY[parity] != sy) {
                    val srcStart = sy * DEFAULT_SENSOR_WIDTH
                    for (x in sourceX.indices) {
                        val i = srcStart + sourceX[x]
                        val linear = if (stillBayerBytes == pixels * 2) {
                            (source[i * 2].toInt() and 255) or ((source[i * 2 + 1].toInt() and 255) shl 8)
                        } else {
                            (source[i].toInt() and 255) * 257
                        }
                        val value = linear ushr (16 - bits)
                        row[x * 2] = value.toByte()
                        row[x * 2 + 1] = (value ushr 8).toByte()
                    }
                    cachedY[parity] = sy
                }
                row.copyInto(strip, j * stride)
            }
            if (fullResDefectModel != null) {
                CmosDefectInjector.injectIntoU16LeStrip(
                    model = fullResDefectModel,
                    strip = strip,
                    width = width,
                    strideBytes = stride,
                    firstRow = firstRow + offset,
                    rowCount = count,
                    dstBitDepth = bits,
                    iso = exposure.iso,
                )
            }
            writeStrided2D(memory, start + offset.toLong() * stride, strip, rowBytes, stride, count)
        }
        return true
    }

    internal data class ExposureParams(
        val durationNanos: Long = NOMINAL_DURATION_NANOS,
        val iso: Int = NOMINAL_ISO,
        val gainR1024: Int = UNITY_GAIN_1024,
        val gainG1024: Int = UNITY_GAIN_1024,
        val gainB1024: Int = UNITY_GAIN_1024,
        val blackLevel12: Int = 0,
    ) {
        val isUnityGain: Boolean get() = gainR1024 == UNITY_GAIN_1024 && gainG1024 == UNITY_GAIN_1024 && gainB1024 == UNITY_GAIN_1024
        val gainSignature: Long
            get() = (gainR1024.toLong() and 0xFFFFL) or
                ((gainG1024.toLong() and 0xFFFFL) shl 16) or
                ((gainB1024.toLong() and 0xFFFFL) shl 32) or
                ((blackLevel12.toLong() and 0xFFFFL) shl 48)
    }

    internal data class StatsConfig(
        val engine: IspStatsSramEngine,
        val reg5c: Long,
        val reg60: Long,
        val reg68: Long = 0L,
        val reg6c: Long = 0L,
        val reg124: Long = 0L,
        val reg128: Long = 0L,
        val reg12c: Long = 0L,
        val reg134: Long = 0L,
        val reg138: Long = 0L,
        val reg13c: Long = 0L,
        val reg1fc: Long = 0L,
        val crop6e0c: Long = 0L,
        val crop6e10: Long = 0L,
        val crop6e14: Long = 0L,
        val crop6e18: Long = 0L,
        val obR: Int = IspStatsSramEngine.DEFAULT_OB_14BIT,
        val obG1: Int = IspStatsSramEngine.DEFAULT_OB_14BIT,
        val obB: Int = IspStatsSramEngine.DEFAULT_OB_14BIT,
        val obG2: Int = IspStatsSramEngine.DEFAULT_OB_14BIT,
    )

    internal data class CropZoom(
        val fracW: Double = 1.0,
        val centerX: Double = 0.5,
        val centerY: Double = 0.5,
        val letterboxFitHeight: Int = 0,
    ) {
        val isZoomed: Boolean get() = fracW < ZOOM_DEADBAND_MAX

        companion object {
            const val ZOOM_DEADBAND_MAX = 0.90
            val FULL_FRAME = CropZoom()
        }
    }

    private data class ResolvedCropRect(
        val cropX: Int,
        val cropY: Int,
        val cropW: Int,
        val cropH: Int,
        val offX: Int,
        val offY: Int,
        val fitW: Int,
        val fitH: Int,
        val zoomed: Boolean,
    ) {
        val cacheKey: Long
            get() {
                val base = (cropX.toLong() shl 36) or
                    (cropY.toLong() shl 24) or
                    (cropW.toLong() shl 12) or
                    cropH.toLong()
                return if (offX == 0 && offY == 0) {
                    base
                } else {
                    val dstPack = (offY.toLong() shl 48) or (fitH.toLong() shl 32) or (offX.toLong() shl 16) or fitW.toLong()
                    base xor (dstPack * 0x9E3779B97F4A7C15UL.toLong())
                }
            }
    }

    private class CachedYuvSlot {
        var rawGeneration: Long = -1L
        var gainSignature: Long = -1L
        var srcW: Int = -1
        var srcH: Int = -1
        var is16Bit: Boolean = false
        var dstW: Int = -1
        var dstH: Int = -1
        var stride: Int = -1
        var isSemiPlanar: Boolean = false
        var isNv12: Boolean = false
        var isYyuv422: Boolean = false
        var peakingCacheKey: Long = 0L
        var cropCacheKey: Long = 0L
        var fusedStateKey: Long = -1L
        var contentVersion: Long = 0L
        var lastUsedSeq: Long = 0L
        var yuvBytes: ByteArray? = null
        var uvBytes: ByteArray? = null

        fun matches(
            generation: Long,
            gainSig: Long,
            srcW: Int,
            srcH: Int,
            is16Bit: Boolean,
            dstW: Int,
            dstH: Int,
            stride: Int,
            isSemiPlanar: Boolean,
            isNv12: Boolean,
            isYyuv422: Boolean,
            peakingCacheKey: Long,
            cropCacheKey: Long,
            yByteCount: Int,
            uvByteCount: Int,
        ): Boolean {
            if (
                rawGeneration != generation ||
                gainSignature != gainSig ||
                this.srcW != srcW ||
                this.srcH != srcH ||
                this.is16Bit != is16Bit ||
                this.dstW != dstW ||
                this.dstH != dstH ||
                this.stride != stride ||
                this.isSemiPlanar != isSemiPlanar ||
                this.isNv12 != isNv12 ||
                this.isYyuv422 != isYyuv422 ||
                this.peakingCacheKey != peakingCacheKey ||
                this.cropCacheKey != cropCacheKey
            ) {
                return false
            }
            val y = yuvBytes ?: return false
            if (y.size < yByteCount) return false
            if (isSemiPlanar) {
                val uv = uvBytes ?: return false
                if (uv.size < uvByteCount) return false
            }
            return true
        }
    }

    private var rawSensorScratch: ByteArray? = null
    private var spareRawScratch: ByteArray? = null
    @Volatile
    private var asyncIspActiveRaw: ByteArray? = null
    private var croppedRawScratch: ByteArray? = null
    private var cachedRawBytes: ByteArray? = null
    private var cachedRawLength: Int = -1
    private var cachedRawSrcW: Int = -1
    private var cachedRawSrcH: Int = -1
    private var cachedRawIs16Bit: Boolean = false
    private var cachedRawSensor: SensorPort? = null
    private var cachedSensorGen: Long = -1L
    private var rawGeneration: Long = 0L
    private var consecutiveRawChanges: Int = 0
    private var sameSensorGenStreak: Int = 0
    internal var directRamFramesWritten: Long = 0L
        private set

    internal var stillFusedFrames: Long = 0L
        private set
    internal var stillStripCacheHits: Long = 0L
        private set
    private class StillStripCache(
        val tick: Long,
        val width: Int,
        val height: Int,
        val gainR1024: Int,
        val gainG1024: Int,
        val gainB1024: Int,
        val blackLevel12: Int,
        val durationNanos: Long,
        val iso: Int,
        val colorSignature: Long,
        val bayerFingerprint: Long,
        val isYyuv422: Boolean,
        val srcW: Int,
        val srcH: Int,
        val srcStride: Int,
        val srcUyvy: ByteArray,
    )
    private var stillStripCache: StillStripCache? = null
    private var lastAeRawGeneration: Long = -1L
    private var lastAeFusedKey: Long = -1L
    private var lastStatsConfig: StatsConfig? = null
    private var lastStatsCropKey = -1L
    private var lastStatsCropKeyAlt = -1L
    private fun isStatsCropUpToDate(cropKey: Long): Boolean =
        lastStatsCropKey == cropKey || lastStatsCropKeyAlt == cropKey
    private fun recordStatsCrop(sameFrameAndConfig: Boolean, cropKey: Long) {
        if (sameFrameAndConfig) {
            if (lastStatsCropKey != cropKey) {
                lastStatsCropKeyAlt = lastStatsCropKey
                lastStatsCropKey = cropKey
            }
        } else {
            lastStatsCropKey = cropKey
            lastStatsCropKeyAlt = -1L
        }
    }
    private class WrittenRingEntry {
        var memory: DmaMemory? = null
        var baseAddr: Long = -1L
        var totalSpan: Long = 0L
        var bytes: ByteArray? = null
        var contentVersion: Long = 0L
        var rowBytes: Int = 0
        var srcStride: Int = 0
        var stride: Int = 0
        var height: Int = 0
        var writeSeq: Long = 0L
    }
    private val writtenRingEntries = Array(12) { WrittenRingEntry() }
    private var ringWriteSeq: Long = 0L
    private var nextSlotContentVersion: Long = 1L
    internal var redundantRingCopiesSkipped: Long = 0L
        private set

    private var slotAccessSeq: Long = 0L
    private val yuvSlots = Array(YUV_CACHE_SLOTS) { CachedYuvSlot() }
    private var srcXMapScratch: IntArray? = null
    private var srcXMapDstW: Int = -1
    private var srcXMapSrcW: Int = -1
    private var srcXMapCropX: Int = -1
    private var srcXMapCropW: Int = -1
    private var srcXMapFitW: Int = -1
    private var srcXMapOffX: Int = -1
    private var srcXMapEndX: Int = -1
    private var srcXMapSameDims: Boolean = false

    private class ColorPipelineSnapshot(
        val pipeline: IspColorPipeline,
        val signature: Long,
        val hasCcm: Boolean,
        val hasYuvMat: Boolean,
        val hasToneLut: Boolean,
        val ccm: IntArray?,
        val yuv: IntArray?,
        val toneLutR: IntArray,
        val toneLutG: IntArray,
        val toneLutB: IntArray,
    )

    private var cachedColorSnapshot: ColorPipelineSnapshot? = null

    private fun snapshotColorPipeline(colorPipeline: IspColorPipeline?): ColorPipelineSnapshot? {
        if (colorPipeline == null) return null
        val sig = colorPipeline.signature
        val hasCcm = colorPipeline.hasCcm
        val hasYuv = colorPipeline.hasYuvMatrix
        val hasTone = colorPipeline.hasToneLut
        val cur = cachedColorSnapshot
        if (cur != null &&
            sig != 0L &&
            cur.pipeline === colorPipeline &&
            cur.signature == sig &&
            cur.hasCcm == hasCcm &&
            cur.hasYuvMat == hasYuv &&
            cur.hasToneLut == hasTone
        ) {
            return cur
        }
        val snap = ColorPipelineSnapshot(
            pipeline = colorPipeline,
            signature = sig,
            hasCcm = hasCcm,
            hasYuvMat = hasYuv,
            hasToneLut = hasTone,
            ccm = if (hasCcm) colorPipeline.ccm.copyOf() else null,
            yuv = if (hasYuv) colorPipeline.yuv.copyOf() else null,
            toneLutR = if (hasTone) colorPipeline.toneLutR.copyOf() else LINEAR_TO_SRGB,
            toneLutG = if (hasTone) colorPipeline.toneLutG.copyOf() else LINEAR_TO_SRGB,
            toneLutB = if (hasTone) colorPipeline.toneLutB.copyOf() else LINEAR_TO_SRGB,
        )
        if (sig != 0L) cachedColorSnapshot = snap
        return snap
    }
    private val ispCfgScratch = IntArray(20)
    private val histYrgbScratch = IntArray(1024)
    private val fusedStatsScratch = IntArray(LiveViewIspFusionRequest.STATS_OUTPUT_WORDS)
    internal var allowNativeSimd: Boolean = true

    private var lastExposedBytes: Int = 0
    private var lastExposedSrcW: Int = 0
    private var lastExposedSrcH: Int = 0
    private var lastExposedIs16Bit: Boolean = false
    private var lastExposedTick: Long = Long.MIN_VALUE
    private var lastExposedSensor: SensorPort? = null
    private var lastExposedDurationNanos: Long = -1L
    private var lastExposedIso: Int = -1
    private var lastExposedLens: LensParameters? = null
    private var lastExposedReqW: Int = -1
    private var lastExposedReqH: Int = -1
    private var lastExposeReusedCachedRaw: Boolean = false
    private var lastExposeSkippedCopyUnchanged: Boolean = false

    internal var cacheHits: Long = 0L
        private set
    internal var cacheMisses: Long = 0L
        private set
    internal var sameTickExposeReuses: Long = 0L
        private set
    internal var sensorGenFastPathHits: Long = 0L
        private set
    internal var arraysEqualsFallbackCalls: Long = 0L
        private set
    internal var gpuFusedIspFrames: Long = 0L
        private set
    private var activeStageProbe: PipelineStageProbe = PipelineStageProbe.NOOP

    fun pumpLiveViewDma(
        tick: Long,
        addr: Long,
        strideLong: Long,
        sizeWord: Long,
        ctrl: Long,
        sensor: SensorPort?,
        memory: DmaMemory?,
        lens: LensParameters?,
        uvAddr: Long = 0L,
        yHighAddr: Long = 0L,
        uvHighAddr: Long = 0L,
        peaking: MfAssistPeakingFilter.PeakingConfig = MfAssistPeakingFilter.DISABLED,
        exposure: ExposureParams = DEFAULT_EXPOSURE_PARAMS,
        statsConfig: StatsConfig? = null,
        colorPipeline: IspColorPipeline? = null,
        yyuv422: Boolean = false,
        cropZoom: CropZoom = CropZoom.FULL_FRAME,
        stageProbe: PipelineStageProbe = PipelineStageProbe.NOOP,
    ): Boolean {
        if (sensor == null || memory == null) return false
        val plane0Addr = ((yHighAddr and 0x3L) shl 32) or (addr and 0xFFFF_FFFFL)
        val plane1Addr = ((uvHighAddr and 0x3L) shl 32) or (uvAddr and 0xFFFF_FFFFL)
        if (plane0Addr == 0L || (ctrl and ENABLE_BIT_28) == 0L) return false

        // Real GFX100S silicon LV0/LV1 +0x18 (outDims) is an 11-bit hardware field per axis (max 2048x2048).
        val width = ((sizeWord and 0x07FFL) + 1L).toInt()
        val height = (((sizeWord ushr 16) and 0x07FFL) + 1L).toInt()
        if (width !in 2..2048 || width % 2 != 0 || height !in 1..2048) return false

        activeStageProbe = stageProbe
        val tok = stageProbe.enterStage(PipelineStage.ISP_CMOS)
        return try {
            if (plane1Addr != 0L) {
                pumpSemiPlanarYuv(tick, plane0Addr, plane1Addr, strideLong, width, height, ctrl, sensor, memory, lens, peaking, exposure, statsConfig, colorPipeline, cropZoom)
            } else {
                pumpPackedUyvy(tick, plane0Addr, strideLong, width, height, sensor, memory, lens, peaking, exposure, statsConfig, colorPipeline, yyuv422, cropZoom)
            }
        } finally {
            stageProbe.exitStage(PipelineStage.ISP_CMOS, tok)
        }
    }

    private fun exposeSensor(
        tick: Long,
        width: Int,
        height: Int,
        sensor: SensorPort,
        lens: LensParameters?,
        exposure: ExposureParams = DEFAULT_EXPOSURE_PARAMS,
    ): Boolean {
        val effDuration = exposure.durationNanos.coerceAtLeast(1L)
        val effIso = exposure.iso.coerceAtLeast(1)
        val effLens = lens ?: DEFAULT_LENS
        val prevRaw = cachedRawBytes
        if (
            prevRaw != null &&
            tick == lastExposedTick &&
            sensor === lastExposedSensor &&
            effDuration == lastExposedDurationNanos &&
            effIso == lastExposedIso &&
            effLens == lastExposedLens &&
            (cachedRawLength == DEFAULT_SENSOR_WIDTH * DEFAULT_SENSOR_HEIGHT * 2 ||
                (lastExposedReqW == width && lastExposedReqH == height))
        ) {
            lastExposedBytes = cachedRawLength
            lastExposedSrcW = cachedRawSrcW
            lastExposedSrcH = cachedRawSrcH
            lastExposedIs16Bit = cachedRawIs16Bit
            lastExposeReusedCachedRaw = true
            lastExposeSkippedCopyUnchanged = false
            sameTickExposeReuses++
            return true
        }
        lastExposeReusedCachedRaw = false
        lastExposeSkippedCopyUnchanged = false
        val rawCapacity = maxOf(DEFAULT_SENSOR_WIDTH * DEFAULT_SENSOR_HEIGHT * 2, width * height * 2)
        val rawBytes = rawSensorScratch?.takeIf { it.size >= rawCapacity }
            ?: ByteArray(rawCapacity).also { rawSensorScratch = it }
        val rawBuf = ByteBuffer.wrap(rawBytes).order(ByteOrder.LITTLE_ENDIAN)
        val cachedGenForExpose = if (prevRaw != null && cachedRawSensor === sensor && cachedSensorGen >= 0L) {
            cachedSensorGen
        } else {
            -1L
        }
        val exposedBytes = try {
            sensor.exposeIfChanged(Exposure(tick, effDuration, effIso, effLens), cachedGenForExpose, rawBuf)
        } catch (_: IllegalStateException) {
            return false
        }
        if (exposedBytes == SensorPort.EXPOSE_UNCHANGED && prevRaw != null && cachedRawSensor === sensor) {
            lastExposedBytes = cachedRawLength
            lastExposedSrcW = cachedRawSrcW
            lastExposedSrcH = cachedRawSrcH
            lastExposedIs16Bit = cachedRawIs16Bit
            lastExposedTick = tick
            lastExposedSensor = sensor
            lastExposedDurationNanos = effDuration
            lastExposedIso = effIso
            lastExposedLens = effLens
            lastExposedReqW = width
            lastExposedReqH = height
            lastExposeSkippedCopyUnchanged = true
            return true
        }
        if (exposedBytes <= 0) return false
        lastExposedBytes = exposedBytes
        when (exposedBytes) {
            DEFAULT_SENSOR_WIDTH * DEFAULT_SENSOR_HEIGHT * 2 -> {
                lastExposedSrcW = DEFAULT_SENSOR_WIDTH
                lastExposedSrcH = DEFAULT_SENSOR_HEIGHT
                lastExposedIs16Bit = true
            }
            width * height * 2 -> {
                lastExposedSrcW = width
                lastExposedSrcH = height
                lastExposedIs16Bit = true
            }
            DEFAULT_SENSOR_WIDTH * DEFAULT_SENSOR_HEIGHT -> {
                lastExposedSrcW = DEFAULT_SENSOR_WIDTH
                lastExposedSrcH = DEFAULT_SENSOR_HEIGHT
                lastExposedIs16Bit = false
            }
            width * height -> {
                lastExposedSrcW = width
                lastExposedSrcH = height
                lastExposedIs16Bit = false
            }
            else -> throw IllegalArgumentException("Unsupported CMOS expose byte count $exposedBytes for ${width}x${height}")
        }
        lastExposedTick = tick
        lastExposedSensor = sensor
        lastExposedDurationNanos = effDuration
        lastExposedIso = effIso
        lastExposedLens = effLens
        lastExposedReqW = width
        lastExposedReqH = height
        return true
    }

    /**
     * Checks whether the newly exposed Bayer buffer matches the cached raw frame and advances
     * [rawGeneration] via zero-copy buffer swap when it changed.
     *
     * Fast-path: when [sensor.currentFrameGeneration] returns a non-negative monotonic token
     * (`>= 0L`), compares that O(1) generation token directly and skips the 1.2 MB `Arrays.equals`
     * full-frame scan completely. Preserves exact `Arrays.equals` fallback when `-1L`.
     */
    private fun updateRawGeneration(
        sensor: SensorPort,
        rawBytes: ByteArray?,
        exposedBytes: Int,
        srcW: Int,
        srcH: Int,
        is16Bit: Boolean,
    ): ByteArray {
        val prevRaw = cachedRawBytes
        if (lastExposeReusedCachedRaw && prevRaw != null) {
            // Same-tick second live-view channel (e.g. IRQ 108 right after IRQ 107) reuses this
            // tick's exposed Bayer buffer without resetting the streaming-motion streak.
            return prevRaw
        }
        if (lastExposeSkippedCopyUnchanged && prevRaw != null) {
            sensorGenFastPathHits++
            sameSensorGenStreak++
            if (sameSensorGenStreak > 2) {
                consecutiveRawChanges = 0
            }
            return prevRaw
        }
        val sensorGen = sensor.currentFrameGeneration()
        if (
            sensorGen >= 0L &&
            prevRaw != null &&
            cachedRawSensor === sensor &&
            cachedSensorGen == sensorGen &&
            cachedRawLength == exposedBytes &&
            cachedRawSrcW == srcW &&
            cachedRawSrcH == srcH &&
            cachedRawIs16Bit == is16Bit
        ) {
            sensorGenFastPathHits++
            sameSensorGenStreak++
            if (sameSensorGenStreak > 2) {
                consecutiveRawChanges = 0
            }
            return prevRaw
        }
        val incoming = checkNotNull(rawBytes)
        if (sensorGen < 0L) {
            arraysEqualsFallbackCalls++
            if (
                prevRaw != null &&
                cachedRawLength == exposedBytes &&
                cachedRawSrcW == srcW &&
                cachedRawSrcH == srcH &&
                cachedRawIs16Bit == is16Bit &&
                Arrays.equals(incoming, 0, exposedBytes, prevRaw, 0, exposedBytes)
            ) {
                sameSensorGenStreak = 0
                consecutiveRawChanges = 0
                return prevRaw
            }
        }
        val nextScratch = if (AsyncPipelineFences.isIspBusy()) {
            val cand = spareRawScratch
            if (cand != null && cand === asyncIspActiveRaw) AsyncPipelineFences.awaitIsp()
            val spare = cand?.takeIf { it.size >= incoming.size } ?: ByteArray(incoming.size)
            spareRawScratch = prevRaw
            spare
        } else {
            if (prevRaw != null && prevRaw.size >= incoming.size) prevRaw else ByteArray(incoming.size)
        }
        cachedRawBytes = incoming
        rawSensorScratch = nextScratch
        cachedRawLength = exposedBytes
        cachedRawSrcW = srcW
        cachedRawSrcH = srcH
        cachedRawIs16Bit = is16Bit
        cachedRawSensor = sensor
        cachedSensorGen = sensorGen
        rawGeneration++
        sameSensorGenStreak = 0
        consecutiveRawChanges++
        clearAllDirectRamCache()
        return incoming
    }

    private fun maybeUpdateAeStats(
        activeRaw: ByteArray,
        srcW: Int,
        srcH: Int,
        is16Bit: Boolean,
        statsConfig: StatsConfig?,
        viewRect: ResolvedCropRect? = null,
    ) {
        if (statsConfig == null) return
        val vx = viewRect?.cropX ?: 0
        val vy = viewRect?.cropY ?: 0
        val vw = viewRect?.cropW ?: srcW
        val vh = viewRect?.cropH ?: srcH
        val viewCropKey = viewRect?.cacheKey ?: 0L
        if (
            lastAeRawGeneration == rawGeneration &&
            lastStatsConfig == statsConfig &&
            isStatsCropUpToDate(viewCropKey) &&
            statsConfig.engine.aeFramesUpdated > 0L
        ) {
            return
        }
        // Prefer CPU L3-resident AVX-512/AVX2 MT Bayer AE + full 13x9 multi-band CDAF (~0.06-0.4 ms)
        // over uploading 1.18 MiB to Vulkan + blocking on vkWaitForFences on the owner thread.
        if (!NativeIspSimdBridge.isBayerAeCdafHistAvailable && VulkanIspStatsBridge.isHardwareGpuAvailable) {
            val activeX0 = vx.coerceIn(0, (srcW - 2).coerceAtLeast(0)) and 1.inv()
            val activeY0 = vy.coerceIn(0, (srcH - 2).coerceAtLeast(0)) and 1.inv()
            val activeW = vw.coerceIn(2, srcW - activeX0) and 1.inv()
            val activeH = vh.coerceIn(2, srcH - activeY0) and 1.inv()
            val gpuStats = VulkanIspStatsBridge.reduceHardware(
                input = activeRaw,
                width = srcW,
                height = srcH,
                inputFormat = if (is16Bit) VulkanIspStatsBridge.FMT_BAYER_RGGB_16LE else VulkanIspStatsBridge.FMT_BAYER_RGGB_8,
                viewX = activeX0,
                viewY = activeY0,
                viewW = activeW,
                viewH = activeH,
                gridCols = 16,
                gridRows = 16,
                stepQuad = if (activeW >= 512 && activeH >= 256) 2 else 1,
                afRoiX0 = activeX0,
                afRoiY0 = activeY0,
                afRoiX1 = activeX0 + activeW,
                afRoiY1 = activeY0 + activeH,
            )
            if (gpuStats != null) {
                statsConfig.engine.ingestGpuStats(
                    stats = gpuStats,
                    srcW = srcW,
                    srcH = srcH,
                    reg5c = statsConfig.reg5c,
                    reg60 = statsConfig.reg60,
                    reg68 = statsConfig.reg68,
                    reg6c = statsConfig.reg6c,
                    obR = statsConfig.obR,
                    obG1 = statsConfig.obG1,
                    obB = statsConfig.obB,
                    obG2 = statsConfig.obG2,
                    reg124 = statsConfig.reg124,
                    reg128 = statsConfig.reg128,
                    reg134 = statsConfig.reg134,
                    reg138 = statsConfig.reg138,
                    commitHist = false,
                )
                val sameFrameAndCfg = lastAeRawGeneration == rawGeneration && lastStatsConfig == statsConfig
                lastAeRawGeneration = rawGeneration
                lastAeFusedKey = -1L
                lastStatsConfig = statsConfig
                recordStatsCrop(sameFrameAndCfg, viewCropKey)
                return
            }
        }
        statsConfig.engine.updateAeFromBayer(
            raw = activeRaw,
            srcW = srcW,
            srcH = srcH,
            is16Bit = is16Bit,
            reg5c = statsConfig.reg5c,
            reg60 = statsConfig.reg60,
            reg68 = statsConfig.reg68,
            reg6c = statsConfig.reg6c,
            reg124 = statsConfig.reg124,
            reg128 = statsConfig.reg128,
            reg12c = statsConfig.reg12c,
            reg134 = statsConfig.reg134,
            reg138 = statsConfig.reg138,
            reg13c = statsConfig.reg13c,
            reg1fc = statsConfig.reg1fc,
            crop6e0c = statsConfig.crop6e0c,
            crop6e10 = statsConfig.crop6e10,
            crop6e14 = statsConfig.crop6e14,
            crop6e18 = statsConfig.crop6e18,
            obR = statsConfig.obR,
            obG1 = statsConfig.obG1,
            obB = statsConfig.obB,
            obG2 = statsConfig.obG2,
            viewX = vx,
            viewY = vy,
            viewW = vw,
            viewH = vh,
        )
        val sameFrameAndCfg = lastAeRawGeneration == rawGeneration && lastStatsConfig == statsConfig
        lastAeRawGeneration = rawGeneration
        lastAeFusedKey = -1L
        lastStatsConfig = statsConfig
        recordStatsCrop(sameFrameAndCfg, viewCropKey)
    }

    private fun findCachedSlot(
        gainSig: Long,
        srcW: Int,
        srcH: Int,
        is16Bit: Boolean,
        dstW: Int,
        dstH: Int,
        stride: Int,
        isSemiPlanar: Boolean,
        isNv12: Boolean,
        isYyuv422: Boolean,
        peakingCacheKey: Long,
        cropCacheKey: Long,
        yByteCount: Int,
        uvByteCount: Int,
    ): CachedYuvSlot? {
        val gen = rawGeneration
        for (slot in yuvSlots) {
            if (slot.matches(gen, gainSig, srcW, srcH, is16Bit, dstW, dstH, stride, isSemiPlanar, isNv12, isYyuv422, peakingCacheKey, cropCacheKey, yByteCount, uvByteCount)) {
                slot.lastUsedSeq = ++slotAccessSeq
                return slot
            }
        }
        return null
    }

    private fun findCachedFusedSlot(
        fusedKey: Long,
        gainSig: Long,
        dstW: Int,
        dstH: Int,
        stride: Int,
        isSemiPlanar: Boolean,
        isNv12: Boolean,
        isYyuv422: Boolean,
        peakingCacheKey: Long,
        cropCacheKey: Long,
        yByteCount: Int,
        uvByteCount: Int,
    ): CachedYuvSlot? {
        if (fusedKey < 0L) return null
        val packedRowBytes = if (isSemiPlanar) dstW else dstW * 2
        for (slot in yuvSlots) {
            val strideMatch = slot.stride == stride || (!isSemiPlanar && slot.stride == packedRowBytes)
            if (
                slot.fusedStateKey == fusedKey &&
                slot.gainSignature == gainSig &&
                slot.dstW == dstW &&
                slot.dstH == dstH &&
                strideMatch &&
                slot.isSemiPlanar == isSemiPlanar &&
                slot.isNv12 == isNv12 &&
                slot.isYyuv422 == isYyuv422 &&
                slot.peakingCacheKey == peakingCacheKey &&
                slot.cropCacheKey == cropCacheKey
            ) {
                val y = slot.yuvBytes ?: continue
                val requiredY = if (slot.stride == stride) yByteCount else (dstH - 1) * slot.stride + packedRowBytes
                if (y.size < requiredY) continue
                if (isSemiPlanar) {
                    val uv = slot.uvBytes ?: continue
                    if (uv.size < uvByteCount) continue
                }
                slot.lastUsedSeq = ++slotAccessSeq
                return slot
            }
        }
        return null
    }

    private fun selectSlotForFill(
        dstW: Int,
        dstH: Int,
        stride: Int,
        isSemiPlanar: Boolean,
        isNv12: Boolean,
        isYyuv422: Boolean = false,
        cropCacheKey: Long = 0L,
    ): CachedYuvSlot {
        val pinned = if (movieRasterBase != -1L && movieNextRow in 1 until movieFrameHeight) movieRasterPinnedSlot else null
        // Prefer reusing the slot that already holds buffers for this exact channel geometry.
        for (slot in yuvSlots) {
            if (
                slot !== pinned &&
                slot.dstW == dstW &&
                slot.dstH == dstH &&
                slot.stride == stride &&
                slot.isSemiPlanar == isSemiPlanar &&
                slot.isNv12 == isNv12 &&
                slot.isYyuv422 == isYyuv422 &&
                slot.cropCacheKey == cropCacheKey
            ) {
                return slot
            }
        }
        // Otherwise evict the least-recently-used unpinned slot.
        var lru: CachedYuvSlot? = null
        for (slot in yuvSlots) {
            if (slot === pinned) continue
            if (lru == null || slot.lastUsedSeq < lru.lastUsedSeq) {
                lru = slot
            }
        }
        return lru ?: yuvSlots[0]
    }

    private fun resolveCropRect(srcW: Int, srcH: Int, dstW: Int, dstH: Int, cropZoom: CropZoom): ResolvedCropRect {
        // Aspect-preserving center-crop ("cover") framing on the CMOS sensor (BUG-V3-2-2):
        // maps a 16:9 (1024x576) optical scene onto 4:3 LCD (1024x768) / EVF (1280x960) by center-cropping
        // the sensor to 4:3 (768x576 @ x=128) with even Bayer alignment, eliminating 96px/120px black bars
        // and double-framing across 4:3, 3:2, 1:1, 5:4, 7:6 while preserving 1.000 square-pixel AR.
        //
        // When `letterboxFitHeight` is set (e.g. Movie Preview AF-S sweep where LV1 temporarily switches
        // from 1024x576 @ slot+96*stride to full 4:3 1024x768 @ slot while LCDC1 continues cropping the
        // centered 1024x576 window at rows [96..671]), aspect-match to `dstW x letterboxFitHeight` centered
        // at `offY = (dstH - letterboxFitHeight) / 2` so horizontal/vertical FoV stays locked at 1.000x
        // without a spurious 1.333x zoom jump during AF-ON.
        val activeFitH = if (cropZoom.letterboxFitHeight in 2 until dstH) cropZoom.letterboxFitHeight else dstH
        val activeOffY = ((dstH - activeFitH) / 2).coerceAtLeast(0)
        val baseCropW: Int
        val baseCropH: Int
        val srcAspect = srcW.toDouble() / srcH.toDouble()
        val dstAspect = dstW.toDouble() / activeFitH.toDouble()
        if (srcW == dstW && srcH == activeFitH) {
            baseCropW = srcW
            baseCropH = srcH
        } else if (srcAspect > dstAspect + 1e-4) {
            baseCropH = (srcH and 1.inv()).coerceAtLeast(2)
            baseCropW = ((baseCropH.toDouble() * dstAspect).roundToInt().coerceIn(2, srcW)) and 1.inv()
        } else if (dstAspect > srcAspect + 1e-4) {
            baseCropW = (srcW and 1.inv()).coerceAtLeast(2)
            baseCropH = ((baseCropW.toDouble() / dstAspect).roundToInt().coerceIn(2, srcH)) and 1.inv()
        } else {
            baseCropW = (srcW and 1.inv()).coerceAtLeast(2)
            baseCropH = (srcH and 1.inv()).coerceAtLeast(2)
        }
        val safeBaseW = baseCropW.coerceIn(2, srcW)
        val safeBaseH = baseCropH.coerceIn(2, srcH)
        if (!cropZoom.isZoomed) {
            val cropX = ((srcW - safeBaseW) / 2) and 1.inv()
            val cropY = ((srcH - safeBaseH) / 2) and 1.inv()
            val isCropped = cropX != 0 || cropY != 0 || safeBaseW != srcW || safeBaseH != srcH
            return ResolvedCropRect(
                cropX = cropX,
                cropY = cropY,
                cropW = safeBaseW,
                cropH = safeBaseH,
                offX = 0,
                offY = activeOffY,
                fitW = dstW,
                fitH = activeFitH,
                zoomed = isCropped,
            )
        }
        // Apply hardware crop zoom (35mm FORMAT MODE 1.23x, MF Dual Display PIC1 5.35x, Focus Check 3.79x..8.04x)
        // relative to the aspect-matched base window so 35mm ON genuinely zooms 1.23x vs 35mm OFF (BUG-V3-2-5).
        var cropW = ((safeBaseW * cropZoom.fracW).roundToInt().coerceIn(32, safeBaseW)) and 1.inv()
        var cropH = ((cropW.toDouble() * activeFitH.toDouble() / dstW.toDouble()).roundToInt()) and 1.inv()
        if (cropH > safeBaseH) {
            cropH = safeBaseH and 1.inv()
            cropW = ((cropH.toDouble() * dstW.toDouble() / activeFitH.toDouble()).roundToInt().coerceIn(32, safeBaseW)) and 1.inv()
        }
        cropW = cropW.coerceIn(32, srcW and 1.inv())
        cropH = cropH.coerceIn(32, srcH and 1.inv())
        val maxCropX = (srcW - cropW).coerceAtLeast(0)
        val maxCropY = (srcH - cropH).coerceAtLeast(0)
        val cropX = ((maxCropX * cropZoom.centerX).roundToInt().coerceIn(0, maxCropX)) and 1.inv()
        val cropY = ((maxCropY * cropZoom.centerY).roundToInt().coerceIn(0, maxCropY)) and 1.inv()
        return ResolvedCropRect(cropX, cropY, cropW, cropH, offX = 0, offY = activeOffY, fitW = dstW, fitH = activeFitH, zoomed = true)
    }

    private fun ensureSrcXMap(dstW: Int, srcW: Int, cropX: Int, cropW: Int, fitW: Int, offX: Int, endX: Int, sameDims: Boolean): IntArray {
        val existing = srcXMapScratch
        if (existing != null &&
            srcXMapDstW == dstW &&
            srcXMapSrcW == srcW &&
            srcXMapCropX == cropX &&
            srcXMapCropW == cropW &&
            srcXMapFitW == fitW &&
            srcXMapOffX == offX &&
            srcXMapEndX == endX &&
            srcXMapSameDims == sameDims
        ) {
            return existing
        }
        val map = IntArray(dstW)
        val maxX = srcW - 1
        if (sameDims && cropX == 0 && cropW == srcW) {
            for (x in 0 until dstW) {
                map[x] = x
            }
        } else {
            for (x in offX until endX) {
                map[x] = (cropX + (((x - offX).toLong() * cropW) / fitW).toInt()).coerceIn(0, maxX)
            }
        }
        srcXMapScratch = map
        srcXMapDstW = dstW
        srcXMapSrcW = srcW
        srcXMapCropX = cropX
        srcXMapCropW = cropW
        srcXMapFitW = fitW
        srcXMapOffX = offX
        srcXMapEndX = endX
        srcXMapSameDims = sameDims
        return map
    }

    private fun invalidateWrittenRings(memory: DmaMemory, baseAddr: Long, totalSpan: Long) {
        val endAddr = baseAddr + totalSpan
        if (directMovieRamAddr >= 0L && directMovieRamAddr < endAddr && (directMovieRamAddr + directMovieRamSpan) > baseAddr) {
            directMovieRamAddr = -1L
        }
        for (e in writtenRingEntries) {
            if (e.memory === memory && e.baseAddr < endAddr && (e.baseAddr + e.totalSpan) > baseAddr) {
                e.contentVersion = 0L
                e.memory = null
            }
        }
    }

    private fun readLeLong(bytes: ByteArray, offset: Int): Long =
        (bytes[offset].toLong() and 0xFFL) or
            ((bytes[offset + 1].toLong() and 0xFFL) shl 8) or
            ((bytes[offset + 2].toLong() and 0xFFL) shl 16) or
            ((bytes[offset + 3].toLong() and 0xFFL) shl 24) or
            ((bytes[offset + 4].toLong() and 0xFFL) shl 32) or
            ((bytes[offset + 5].toLong() and 0xFFL) shl 40) or
            ((bytes[offset + 6].toLong() and 0xFFL) shl 48) or
            ((bytes[offset + 7].toLong() and 0xFFL) shl 56)

    private fun spotCheckMatches(
        bytes: ByteArray,
        directDst: MemorySegment,
        rowBytes: Int,
        srcStride: Int,
        dstStride: Int,
        height: Int,
    ): Boolean {
        if (rowBytes < 8 || height <= 0) return false
        val layout = ValueLayout.JAVA_LONG_UNALIGNED
        val r0 = 0
        val r1 = height ushr 2
        val r2 = height ushr 1
        val r3 = (height * 3) ushr 2
        val r4 = height - 1
        val cMid = ((rowBytes - 8) ushr 1).coerceAtLeast(0)
        val cEnd = rowBytes - 8
        return directDst.get(layout, (r0 * dstStride).toLong()) == readLeLong(bytes, r0 * srcStride) &&
            directDst.get(layout, (r0 * dstStride + cEnd).toLong()) == readLeLong(bytes, r0 * srcStride + cEnd) &&
            directDst.get(layout, (r1 * dstStride + cMid).toLong()) == readLeLong(bytes, r1 * srcStride + cMid) &&
            directDst.get(layout, (r2 * dstStride).toLong()) == readLeLong(bytes, r2 * srcStride) &&
            directDst.get(layout, (r2 * dstStride + cMid).toLong()) == readLeLong(bytes, r2 * srcStride + cMid) &&
            directDst.get(layout, (r2 * dstStride + cEnd).toLong()) == readLeLong(bytes, r2 * srcStride + cEnd) &&
            directDst.get(layout, (r3 * dstStride + cMid).toLong()) == readLeLong(bytes, r3 * srcStride + cMid) &&
            directDst.get(layout, (r4 * dstStride + cEnd).toLong()) == readLeLong(bytes, r4 * srcStride + cEnd)
    }

    private fun writeStrided2D(
        memory: DmaMemory,
        baseAddr: Long,
        bytes: ByteArray,
        rowBytes: Int,
        stride: Int,
        height: Int,
        contentVersion: Long = 0L,
        srcStride: Int = stride,
    ) {
        if (height <= 0 || rowBytes <= 0) return
        val totalSpan = (height - 1).toLong() * stride.toLong() + rowBytes.toLong()
        if (memory is DirectGuestRamPort) {
            val directDst = memory.sliceDirect(baseAddr, totalSpan, write = true)
            if (directDst != null) {
                preserveActiveDirectMovieSourceIfOverlapping(memory, baseAddr, totalSpan)
                invalidateDirectRamCacheIfOverlapping(memory, baseAddr, totalSpan)
                if (contentVersion > 0L && totalSpan >= 65536L) {
                    for (e in writtenRingEntries) {
                        if (
                            e.memory === memory &&
                            e.baseAddr == baseAddr &&
                            e.contentVersion == contentVersion &&
                            e.bytes === bytes &&
                            e.rowBytes == rowBytes &&
                            e.srcStride == srcStride &&
                            e.stride == stride &&
                            e.height == height &&
                            (ringWriteSeq - e.writeSeq) <= 16L &&
                            spotCheckMatches(bytes, directDst, rowBytes, srcStride, stride, height)
                        ) {
                            e.writeSeq = ++ringWriteSeq
                            directRamFramesWritten++
                            redundantRingCopiesSkipped++
                            return
                        }
                    }
                }
                if (srcStride == rowBytes && stride == rowBytes && totalSpan <= 4_194_304L) {
                    MemorySegment.copy(bytes, 0, directDst, ValueLayout.JAVA_BYTE, 0L, height * rowBytes)
                } else if (srcStride != stride) {
                    val srcSpan = (height - 1).toLong() * srcStride.toLong() + rowBytes.toLong()
                    if (!(srcStride >= rowBytes && stride >= rowBytes && bytes.size.toLong() >= srcSpan &&
                            NativeIspSimdBridge.copyStrided2dExDirect(
                                MemorySegment.ofArray(bytes),
                                srcStride,
                                directDst,
                                stride,
                                rowBytes,
                                height,
                                0,
                            ))
                    ) {
                        for (row in 0 until height) {
                            MemorySegment.copy(
                                bytes,
                                row * srcStride,
                                directDst,
                                ValueLayout.JAVA_BYTE,
                                row.toLong() * stride.toLong(),
                                rowBytes,
                            )
                        }
                    }
                } else if (!NativeIspSimdBridge.copyStrided2dDirect(bytes, directDst, rowBytes, stride, height)) {
                    if (stride == rowBytes) {
                        MemorySegment.copy(bytes, 0, directDst, ValueLayout.JAVA_BYTE, 0L, height * rowBytes)
                    } else {
                        for (row in 0 until height) {
                            val offset = row * stride
                            MemorySegment.copy(bytes, offset, directDst, ValueLayout.JAVA_BYTE, offset.toLong(), rowBytes)
                        }
                    }
                }
                memory.notifyDirectWrite(baseAddr, totalSpan)
                directRamFramesWritten++
                if (contentVersion > 0L && totalSpan >= 65536L) {
                    var target: WrittenRingEntry? = null
                    var lru = writtenRingEntries[0]
                    for (e in writtenRingEntries) {
                        if (e.memory === memory && e.baseAddr == baseAddr) {
                            target = e
                            break
                        }
                        if (e.writeSeq < lru.writeSeq) lru = e
                    }
                    val slotEntry = target ?: lru
                    slotEntry.memory = memory
                    slotEntry.baseAddr = baseAddr
                    slotEntry.totalSpan = totalSpan
                    slotEntry.bytes = bytes
                    slotEntry.contentVersion = contentVersion
                    slotEntry.rowBytes = rowBytes
                    slotEntry.srcStride = srcStride
                    slotEntry.stride = stride
                    slotEntry.height = height
                    slotEntry.writeSeq = ++ringWriteSeq
                } else {
                    invalidateWrittenRings(memory, baseAddr, totalSpan)
                }
                return
            }
        }
        if (srcStride == rowBytes && stride == rowBytes) {
            memory.write(baseAddr, ByteBuffer.wrap(bytes, 0, height * rowBytes))
            return
        }
        for (row in 0 until height) {
            memory.write(baseAddr + row.toLong() * stride.toLong(), ByteBuffer.wrap(bytes, row * srcStride, rowBytes))
        }
    }

    private fun buildFusedStatsRequest(
        srcW: Int,
        srcH: Int,
        statsConfig: StatsConfig,
        viewRect: ResolvedCropRect,
    ): LiveViewIspStatsRequest {
        val activeX0 = viewRect.cropX.coerceIn(0, (srcW - 2).coerceAtLeast(0)) and 1.inv()
        val activeY0 = viewRect.cropY.coerceIn(0, (srcH - 2).coerceAtLeast(0)) and 1.inv()
        val activeW = viewRect.cropW.coerceIn(2, srcW - activeX0) and 1.inv()
        val activeH = viewRect.cropH.coerceIn(2, srcH - activeY0) and 1.inv()
        val gridCols = 16
        val gridRows = 16
        val stepQuad = if (activeW >= 512 && activeH >= 256) 2 else 1

        // Map hardware AF ROI (0xFFF70124/128/12C or 0xFFF70134/138/13C) into active viewport
        // coordinates matching IspStatsSramEngine.updateCdafFromBayer; defaults to full viewport.
        var afRoiX0 = activeX0
        var afRoiY0 = activeY0
        var afRoiX1 = activeX0 + activeW
        var afRoiY1 = activeY0 + activeH
        val usePrimaryAf = statsConfig.reg124 != 0L && statsConfig.reg128 != 0L
        val useSecondaryAf = !usePrimaryAf && statsConfig.reg134 != 0L && statsConfig.reg138 != 0L
        if (usePrimaryAf || useSecondaryAf) {
            val afX0: Int
            val afCols: Int
            val afCellW: Int
            val afY0: Int
            val afRows: Int
            val afCellH: Int
            val afGapX: Int
            val afGapY: Int
            if (usePrimaryAf) {
                afX0 = ((statsConfig.reg124 ushr 16) and 0xFFFL).toInt()
                afCols = (((statsConfig.reg124 ushr 12) and 0xFL).toInt() + 1).coerceIn(1, IspStatsSramEngine.AF_MAX_COLS)
                afCellW = ((statsConfig.reg124 and 0x1FFL).toInt() + 1).coerceAtLeast(2)
                afY0 = ((statsConfig.reg128 ushr 16) and 0xFFFL).toInt()
                afRows = (((statsConfig.reg128 ushr 12) and 0xFL).toInt() + 1).coerceIn(1, IspStatsSramEngine.AF_MAX_ROWS)
                afCellH = ((statsConfig.reg128 and 0x1FFL).toInt() + 1).coerceAtLeast(2)
                afGapX = ((statsConfig.reg12c ushr 16) and 0x1FFL).toInt()
                afGapY = (statsConfig.reg12c and 0x1FFL).toInt()
            } else {
                afX0 = ((statsConfig.reg134 ushr 16) and 0xFFFL).toInt()
                afCols = (((statsConfig.reg134 ushr 8) and 0xFL).toInt() + 1).coerceIn(1, IspStatsSramEngine.AF_MAX_COLS)
                afCellW = ((statsConfig.reg134 and 0xFFL).toInt() + 1).coerceAtLeast(2)
                afY0 = ((statsConfig.reg138 ushr 16) and 0xFFFL).toInt()
                afRows = (((statsConfig.reg138 ushr 8) and 0xFL).toInt() + 1).coerceIn(1, IspStatsSramEngine.AF_MAX_ROWS)
                afCellH = ((statsConfig.reg138 and 0xFFL).toInt() + 1).coerceAtLeast(2)
                afGapX = ((statsConfig.reg13c ushr 16) and 0xFFL).toInt()
                afGapY = (statsConfig.reg13c and 0xFFL).toInt()
            }
            val afEndX = afX0 + afCols * afCellW + (afCols - 1) * afGapX
            val afEndY = afY0 + afRows * afCellH + (afRows - 1) * afGapY
            val c1W = (statsConfig.crop6e14 and 0x1FFFL).toInt()
            val c1H = (statsConfig.crop6e18 and 0x7FFFL).toInt()
            val c0W = (statsConfig.crop6e0c and 0x7FFFL).toInt()
            val c0H = (statsConfig.crop6e10 and 0x7FFFL).toInt()
            val r1fcW = if (statsConfig.reg1fc != 0L) ((statsConfig.reg1fc and 0x3FFFL).toInt() + 1) else 0
            val r1fcH = if (statsConfig.reg1fc != 0L) (((statsConfig.reg1fc ushr 16) and 0x3FFFL).toInt() + 1) else 0
            val hwFullW = when {
                r1fcW >= afEndX && r1fcH >= afEndY && r1fcW >= 2 && r1fcH >= 2 -> r1fcW
                c1W >= afEndX && c1H >= afEndY && c1W >= 2 && c1H >= 2 -> c1W
                c0W >= afEndX && c0H >= afEndY && c0W >= 2 && c0H >= 2 -> c0W
                else -> maxOf(srcW, afEndX).coerceAtLeast(2)
            }
            val hwFullH = when {
                r1fcW >= afEndX && r1fcH >= afEndY && r1fcW >= 2 && r1fcH >= 2 -> r1fcH
                c1W >= afEndX && c1H >= afEndY && c1W >= 2 && c1H >= 2 -> c1H
                c0W >= afEndX && c0H >= afEndY && c0W >= 2 && c0H >= 2 -> c0H
                else -> maxOf(srcH, afEndY).coerceAtLeast(2)
            }
            val viewEndX = activeX0 + activeW
            val viewEndY = activeY0 + activeH
            afRoiX0 = (activeX0 + ((afX0.toDouble() / hwFullW) * activeW).toInt()).coerceIn(activeX0, (viewEndX - 2).coerceAtLeast(activeX0)) and 1.inv()
            afRoiY0 = (activeY0 + ((afY0.toDouble() / hwFullH) * activeH).toInt()).coerceIn(activeY0, (viewEndY - 2).coerceAtLeast(activeY0)) and 1.inv()
            afRoiX1 = (activeX0 + ((afEndX.toDouble() / hwFullW) * activeW).toInt()).coerceIn(afRoiX0 + 2, viewEndX)
            afRoiY1 = (activeY0 + ((afEndY.toDouble() / hwFullH) * activeH).toInt()).coerceIn(afRoiY0 + 2, viewEndY)
        }

        return LiveViewIspStatsRequest(
            viewX = activeX0,
            viewY = activeY0,
            viewW = activeW,
            viewH = activeH,
            gridCols = gridCols,
            gridRows = gridRows,
            stepQuad = stepQuad,
            awbHighlightThresh10 = 960,
            afRoiX0 = afRoiX0,
            afRoiY0 = afRoiY0,
            afRoiX1 = afRoiX1,
            afRoiY1 = afRoiY1,
            flags = VulkanIspStatsBridge.FLAG_ALL,
        )
    }

    private fun ingestFusedGpuStats(
        statsConfig: StatsConfig,
        statsReq: LiveViewIspStatsRequest,
        gpuMs: Double,
        viewRect: ResolvedCropRect,
        fusedKey: Long,
    ) {
        val snapshot = VulkanIspStatsBridge.decodeOutputWords(
            raw = fusedStatsScratch,
            gridCols = statsReq.gridCols,
            gridRows = statsReq.gridRows,
            stepQuad = statsReq.stepQuad,
            gpuMs = gpuMs,
            usedGpu = true,
        )
        statsConfig.engine.ingestGpuStats(
            stats = snapshot,
            srcW = DEFAULT_SENSOR_WIDTH,
            srcH = DEFAULT_SENSOR_HEIGHT,
            reg5c = statsConfig.reg5c,
            reg60 = statsConfig.reg60,
            reg68 = statsConfig.reg68,
            reg6c = statsConfig.reg6c,
            obR = statsConfig.obR,
            obG1 = statsConfig.obG1,
            obB = statsConfig.obB,
            obG2 = statsConfig.obG2,
            reg124 = statsConfig.reg124,
            reg128 = statsConfig.reg128,
            reg134 = statsConfig.reg134,
            reg138 = statsConfig.reg138,
            commitHist = true,
        )
        val sameFusedAndCfg = lastAeFusedKey == fusedKey && lastStatsConfig == statsConfig
        lastAeRawGeneration = -1L
        lastStatsConfig = statsConfig
        recordStatsCrop(sameFusedAndCfg, viewRect.cacheKey)
    }

    private fun buildFusedIspRequest(
        tick: Long,
        dstW: Int,
        dstH: Int,
        stride: Int,
        outputFormat: Int,
        lens: LensParameters?,
        peaking: MfAssistPeakingFilter.PeakingConfig,
        exposure: ExposureParams,
        colorPipeline: IspColorPipeline?,
        cropRect: ResolvedCropRect? = null,
        statsRequest: LiveViewIspStatsRequest? = null,
        outStatsWords: IntArray? = null,
        asyncAllowed: Boolean = false,
    ): LiveViewIspFusionRequest {
        val hasCcm = colorPipeline?.hasCcm == true
        val hasYuvMat = colorPipeline?.hasYuvMatrix == true
        val monoMode = colorPipeline?.monochromeMode == true
        val activeCrop = cropRect?.takeIf { it.zoomed }
        var flags = 0
        if (hasCcm) flags = flags or LiveViewIspFusionRequest.FLAG_HAS_CCM
        if (hasYuvMat) flags = flags or LiveViewIspFusionRequest.FLAG_HAS_YUV_MAT
        if (monoMode) flags = flags or LiveViewIspFusionRequest.FLAG_MONO_MODE
        if (peaking.enabled) flags = flags or LiveViewIspFusionRequest.FLAG_PEAKING_ENABLED
        if (activeCrop != null) flags = flags or LiveViewIspFusionRequest.FLAG_SRC_CROP
        val hasTone = colorPipeline?.hasToneLut == true
        val colorSnap = snapshotColorPipeline(colorPipeline)
        return LiveViewIspFusionRequest(
            exposure = Exposure(
                startTick = tick,
                durationNanos = exposure.durationNanos.coerceAtLeast(1L),
                iso = exposure.iso.coerceAtLeast(1),
                lens = lens ?: DEFAULT_LENS,
            ),
            dstWidth = dstW,
            dstHeight = dstH,
            dstStrideBytes = stride,
            outputFormat = outputFormat,
            flags = flags,
            offX = activeCrop?.cropX ?: (cropRect?.offX ?: 0),
            offY = activeCrop?.cropY ?: (cropRect?.offY ?: 0),
            fitW = activeCrop?.cropW ?: (cropRect?.fitW ?: dstW),
            fitH = activeCrop?.cropH ?: (cropRect?.fitH ?: dstH),
            gainR1024 = exposure.gainR1024,
            gainG1024 = exposure.gainG1024,
            gainB1024 = exposure.gainB1024,
            yuvShift = colorPipeline?.yuvShift ?: 10,
            ccm = if (hasCcm) colorSnap?.ccm else null,
            yuvMat = if (hasYuvMat) colorSnap?.yuv else null,
            lutR = if (hasTone) colorSnap?.toneLutR else null,
            lutG = if (hasTone) colorSnap?.toneLutG else null,
            lutB = if (hasTone) colorSnap?.toneLutB else null,
            peakingThreshold = peaking.effectiveThreshold,
            peakingHiY = peaking.highlightY,
            peakingHiCb = peaking.cb,
            peakingHiCr = peaking.cr,
            statsRequest = statsRequest,
            outStatsWords = outStatsWords,
            asyncAllowed = asyncAllowed,
            colorPipelineSignature = colorPipeline?.signature ?: 0L,
            blackLevel12 = if (colorPipeline?.hasObPivot == true) 0 else exposure.blackLevel12.coerceIn(0, 4094),
        )
    }

    private fun pumpPackedUyvy(
        tick: Long,
        addr: Long,
        strideLong: Long,
        width: Int,
        height: Int,
        sensor: SensorPort,
        memory: DmaMemory,
        lens: LensParameters?,
        peaking: MfAssistPeakingFilter.PeakingConfig,
        exposure: ExposureParams,
        statsConfig: StatsConfig?,
        colorPipeline: IspColorPipeline?,
        yyuv422: Boolean = false,
        cropZoom: CropZoom = CropZoom.FULL_FRAME,
        consumePacked: ((ByteArray) -> Unit)? = null,
    ): Boolean {
        if (strideLong !in (width * 2L)..MAX_STRIDE_BYTES) return false
        val stride = strideLong.toInt()
        val rowBytes = width * 2
        val byteCountLong = (height - 1).toLong() * strideLong + rowBytes.toLong()
        if (byteCountLong !in 1L..MAX_FRAME_BYTES) return false
        val byteCount = byteCountLong.toInt()

        if (consumePacked == null) {
            try {
                memory.check(addr, byteCountLong, true)
            } catch (_: IllegalArgumentException) {
                return false
            }
        }
        fun deliver(frame: ByteArray, contentVersion: Long = 0L, srcStride: Int = stride) {
            if (consumePacked == null) writeStrided2D(memory, addr, frame, rowBytes, stride, height, contentVersion, srcStride)
            else consumePacked(frame)
        }

        // GPU-Resident Optics -> CMOS -> ISP Demosaic [+ GPU ISP Stats Reduction] Fusion fast path:
        // Runs Pass 0..6 in ONE single Vulkan command buffer (including 4:3 LCD/EVF aspect crop via
        // FLAG_SRC_CROP and 9,280 B AE/Hist/CDAF stats readback) with ZERO 1.2 MB Bayer host readback!
        val baseCropSpec = if (cropZoom.letterboxFitHeight > 0) {
            CropZoom(letterboxFitHeight = cropZoom.letterboxFitHeight)
        } else {
            CropZoom.FULL_FRAME
        }
        if (statsConfig == null || sensor.supportsFusedIspStats()) {
            val baseViewRect = resolveCropRect(DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, width, height, baseCropSpec)
            val cropRect = if (cropZoom.isZoomed) resolveCropRect(DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, width, height, cropZoom) else baseViewRect
            if (!(cropRect.zoomed && (cropRect.offY > 0 || cropRect.fitH < height))) {
            val cropKey = cropRect.cacheKey
            val gainSig = exposure.gainSignature xor (colorPipeline?.signature ?: 0L)
            val fusedExposure = Exposure(
                startTick = tick,
                durationNanos = exposure.durationNanos.coerceAtLeast(1L),
                iso = exposure.iso.coerceAtLeast(1),
                lens = lens ?: DEFAULT_LENS,
            )
            val fusedKey = sensor.fusedFrameStateKey(fusedExposure)
            val statsUpToDate = statsConfig == null || (
                fusedKey >= 0L &&
                    lastAeFusedKey == fusedKey &&
                    lastStatsConfig == statsConfig &&
                    isStatsCropUpToDate(baseViewRect.cacheKey) &&
                    statsConfig.engine.aeFramesUpdated > 0L &&
                    statsConfig.engine.histFramesUpdated > 0L
                )
            if (fusedKey >= 0L && statsUpToDate) {
                val fusedHit = findCachedFusedSlot(
                    fusedKey = fusedKey,
                    gainSig = gainSig,
                    dstW = width,
                    dstH = height,
                    stride = stride,
                    isSemiPlanar = false,
                    isNv12 = false,
                    isYyuv422 = yyuv422,
                    peakingCacheKey = peaking.cacheKey,
                    cropCacheKey = cropKey,
                    yByteCount = byteCount,
                    uvByteCount = 0,
                )
                if (fusedHit != null) {
                    cacheHits++
                    deliver(checkNotNull(fusedHit.yuvBytes), fusedHit.contentVersion, fusedHit.stride)
                    return true
                }
            }
            // Store fused packed outputs tightly packed (stride = rowBytes) so channels sharing the
            // same (dstW, dstH) with different guest RAM pitches (e.g. LV0 2560B vs LV1/RECC 2048B)
            // reuse one Vulkan GPU dispatch and read back with a single contiguous memcpy.
            val packedByteCount = height * rowBytes
            val slot = selectSlotForFill(width, height, rowBytes, false, false, yyuv422, cropKey)
            val frameBytes = slot.yuvBytes?.takeIf { it.size >= packedByteCount }
                ?: ByteArray(packedByteCount).also { slot.yuvBytes = it }
            val statsReq = if (statsUpToDate) {
                null
            } else {
                buildFusedStatsRequest(DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, statsConfig, baseViewRect)
            }
            val fusedReq = buildFusedIspRequest(
                tick = tick,
                dstW = width,
                dstH = height,
                stride = rowBytes,
                outputFormat = if (yyuv422) LiveViewIspFusionRequest.FMT_YYUV422 else LiveViewIspFusionRequest.FMT_UYVY422,
                lens = lens,
                peaking = peaking,
                exposure = exposure,
                colorPipeline = colorPipeline,
                cropRect = cropRect,
                statsRequest = statsReq,
                outStatsWords = if (statsReq != null) fusedStatsScratch else null,
                asyncAllowed = asyncDirectEnabled,
            )
            if (sensor.tryExposeFusedIspYuv(fusedReq, frameBytes, null) && (statsReq == null || fusedReq.statsProduced)) {
                activeStageProbe.setIspBackend(PipelineStage.BACKEND_VULKAN_GPU)
                gpuFusedIspFrames++
                cacheMisses++
                rawGeneration++
                if (statsConfig != null && statsReq != null) {
                    ingestFusedGpuStats(statsConfig, statsReq, fusedReq.statsGpuMs, baseViewRect, fusedKey)
                    lastAeFusedKey = fusedKey
                }
                slot.rawGeneration = rawGeneration
                slot.gainSignature = gainSig
                slot.srcW = DEFAULT_SENSOR_WIDTH
                slot.srcH = DEFAULT_SENSOR_HEIGHT
                slot.is16Bit = true
                slot.dstW = width
                slot.dstH = height
                slot.stride = rowBytes
                slot.isSemiPlanar = false
                slot.isNv12 = false
                slot.isYyuv422 = yyuv422
                slot.peakingCacheKey = peaking.cacheKey
                slot.cropCacheKey = cropKey
                slot.fusedStateKey = fusedKey
                slot.contentVersion = ++nextSlotContentVersion
                slot.lastUsedSeq = ++slotAccessSeq
                deliver(frameBytes, slot.contentVersion, rowBytes)
                return true
            }
            }
        }

        if (!exposeSensor(tick, width, height, sensor, lens, exposure)) return false
        val rawBytes = rawSensorScratch
        val exposedBytes = lastExposedBytes
        val srcW = lastExposedSrcW
        val srcH = lastExposedSrcH
        val is16Bit = lastExposedIs16Bit

        val activeRaw = updateRawGeneration(sensor, rawBytes, exposedBytes, srcW, srcH, is16Bit)
        val baseViewRect = resolveCropRect(srcW, srcH, width, height, baseCropSpec)
        maybeUpdateAeStats(activeRaw, srcW, srcH, is16Bit, statsConfig, baseViewRect)
        val cropRect = if (cropZoom.isZoomed) resolveCropRect(srcW, srcH, width, height, cropZoom) else baseViewRect
        val cropKey = cropRect.cacheKey
        val gainSig = exposure.gainSignature xor (colorPipeline?.signature ?: 0L)
        val hit = findCachedSlot(gainSig, srcW, srcH, is16Bit, width, height, stride, false, false, yyuv422, peaking.cacheKey, cropKey, byteCount, 0)
        if (hit != null && (statsConfig == null || statsConfig.engine.histFramesUpdated > 0L)) {
            cacheHits++
            deliver(checkNotNull(hit.yuvBytes), hit.contentVersion)
            return true
        }

        // Direct guest-RAM-to-guest-RAM reuse across LV0/LV1 and multi-buffer rings on the same
        // sensor frame (zero double-demosaic, zero heap ByteArray bounce, and zero copy on ring wrap).
        val canShareForMovie = width == DEFAULT_SENSOR_WIDTH &&
            height == DEFAULT_SENSOR_HEIGHT &&
            !peaking.enabled &&
            !cropRect.zoomed
        if (consumePacked == null && memory is DirectGuestRamPort && (statsConfig == null || statsConfig.engine.histFramesUpdated > 0L)) {
            var matchedExact: DirectRamCacheRecord? = null
            var matchedSwizzle: DirectRamCacheRecord? = null
            for (c in directRamCacheSlots) {
                if (
                    c.memory === memory &&
                    c.addr >= 0L &&
                    !c.isSemiPlanar &&
                    c.rawGeneration == rawGeneration &&
                    c.gainSignature == gainSig &&
                    c.srcW == srcW &&
                    c.srcH == srcH &&
                    c.is16Bit == is16Bit &&
                    c.dstW == width &&
                    c.dstH == height &&
                    c.peakingCacheKey == peaking.cacheKey &&
                    c.cropCacheKey == cropKey
                ) {
                    if (addr == c.addr && stride == c.stride && yyuv422 == c.isYyuv422) {
                        val existingSeg = memory.sliceDirect(addr, byteCountLong, write = false)
                        if (existingSeg != null && (!c.spotsCaptured || verifyDirectRamSpots(c, existingSeg, rowBytes, stride, height))) {
                            c.lastUsedSeq = ++directRamAccessSeq
                            if (canShareForMovie) {
                                directMovieRamAddr = addr
                                directMovieRamSpan = byteCountLong
                                directMovieRamStride = stride
                                directMovieRamYyuv422 = yyuv422
                                directMovieRamRawGen = rawGeneration
                                directMovieRamGainSig = gainSig
                                directMovieRamFusedKey = sensor.fusedFrameStateKey(
                                    Exposure(tick, exposure.durationNanos.coerceAtLeast(1L), exposure.iso.coerceAtLeast(1), lens ?: DEFAULT_LENS),
                                )
                                directMovieRamSensor = sensor
                            }
                            cacheHits++
                            directRamFramesWritten++
                            redundantRingCopiesSkipped++
                            return true
                        } else {
                            c.clear()
                            continue
                        }
                    }
                    if (yyuv422 == c.isYyuv422) {
                        if (matchedExact == null || c.stride == stride) matchedExact = c
                    } else if (matchedSwizzle == null) {
                        matchedSwizzle = c
                    }
                }
            }
            val c = matchedExact ?: matchedSwizzle
            if (c != null) {
                val disjoint = (addr + byteCountLong <= c.addr) || (c.addr + c.span <= addr)
                if (disjoint) {
                    val srcSeg = memory.sliceDirect(c.addr, c.span, write = false)
                    val dstSeg = memory.sliceDirect(addr, byteCountLong, write = true)
                    if (srcSeg != null && dstSeg != null && (!c.spotsCaptured || verifyDirectRamSpots(c, srcSeg, rowBytes, c.stride, height))) {
                        AsyncPipelineFences.awaitScalerIfOverlapping(addr, byteCountLong)
                        preserveActiveDirectMovieSourceIfOverlapping(memory, addr, byteCountLong)
                        val swizzleMode = when {
                            yyuv422 == c.isYyuv422 -> 0
                            c.isYyuv422 && !yyuv422 -> 1
                            else -> 2
                        }
                        val srcStrideCopy = c.stride
                        val useContigCopy = swizzleMode == 0 && srcStrideCopy == rowBytes && stride == rowBytes && byteCountLong <= 4_194_304L
                        val ispWorker = if (asyncDirectEnabled) AsyncPipelineFences.ispThread() else null
                        if (ispWorker != null && srcSeg.isAccessibleBy(ispWorker) && dstSeg.isAccessibleBy(ispWorker)) {
                            c.lastUsedSeq = ++directRamAccessSeq
                            invalidateDirectRamCacheIfOverlapping(memory, addr, byteCountLong)
                            invalidateWrittenRings(memory, addr, byteCountLong)
                            val dstRec = selectDirectRamSlotByAddr(memory, addr).also { r ->
                                r.memory = memory
                                r.addr = addr
                                r.uvAddr = -1L
                                r.stride = stride
                                r.span = byteCountLong
                                r.uvSpan = 0L
                                r.rawGeneration = rawGeneration
                                r.gainSignature = gainSig
                                r.srcW = srcW
                                r.srcH = srcH
                                r.is16Bit = is16Bit
                                r.dstW = width
                                r.dstH = height
                                r.isSemiPlanar = false
                                r.isNv12 = false
                                r.isYyuv422 = yyuv422
                                r.peakingCacheKey = peaking.cacheKey
                                r.cropCacheKey = cropKey
                                r.lastUsedSeq = ++directRamAccessSeq
                                r.spotsCaptured = false
                            }
                            if (canShareForMovie) {
                                directMovieRamAddr = addr
                                directMovieRamSpan = byteCountLong
                                directMovieRamStride = stride
                                directMovieRamYyuv422 = yyuv422
                                directMovieRamRawGen = rawGeneration
                                directMovieRamGainSig = gainSig
                                directMovieRamFusedKey = sensor.fusedFrameStateKey(
                                    Exposure(tick, exposure.durationNanos.coerceAtLeast(1L), exposure.iso.coerceAtLeast(1), lens ?: DEFAULT_LENS),
                                )
                                directMovieRamSensor = sensor
                            }
                            memory.notifyDirectWrite(addr, byteCountLong)
                            AsyncPipelineFences.submitIsp {
                                if (useContigCopy) {
                                    MemorySegment.copy(srcSeg, 0L, dstSeg, 0L, byteCountLong)
                                } else {
                                    check(
                                        NativeIspSimdBridge.copyStrided2dExDirect(
                                            srcSeg, srcStrideCopy, dstSeg, stride, rowBytes, height, swizzleMode,
                                        ),
                                    ) { "Async copyStrided2dExDirect failed" }
                                }
                                captureDirectRamSpots(dstRec, dstSeg, rowBytes, stride, height)
                                dstRec.spotsCaptured = true
                            }
                            cacheHits++
                            directRamFramesWritten++
                            return true
                        }
                        AsyncPipelineFences.awaitIsp()
                        val copied = if (useContigCopy) {
                            MemorySegment.copy(srcSeg, 0L, dstSeg, 0L, byteCountLong)
                            true
                        } else {
                            NativeIspSimdBridge.copyStrided2dExDirect(srcSeg, srcStrideCopy, dstSeg, stride, rowBytes, height, swizzleMode)
                        }
                        if (copied) {
                            c.lastUsedSeq = ++directRamAccessSeq
                            invalidateDirectRamCacheIfOverlapping(memory, addr, byteCountLong)
                            memory.notifyDirectWrite(addr, byteCountLong)
                            invalidateWrittenRings(memory, addr, byteCountLong)
                            selectDirectRamSlotByAddr(memory, addr).also { dstRec ->
                                dstRec.memory = memory
                                dstRec.addr = addr
                                dstRec.uvAddr = -1L
                                dstRec.stride = stride
                                dstRec.span = byteCountLong
                                dstRec.uvSpan = 0L
                                dstRec.rawGeneration = rawGeneration
                                dstRec.gainSignature = gainSig
                                dstRec.srcW = srcW
                                dstRec.srcH = srcH
                                dstRec.is16Bit = is16Bit
                                dstRec.dstW = width
                                dstRec.dstH = height
                                dstRec.isSemiPlanar = false
                                dstRec.isNv12 = false
                                dstRec.isYyuv422 = yyuv422
                                dstRec.peakingCacheKey = peaking.cacheKey
                                dstRec.cropCacheKey = cropKey
                                dstRec.lastUsedSeq = ++directRamAccessSeq
                                captureDirectRamSpots(dstRec, dstSeg, rowBytes, stride, height)
                                dstRec.spotsCaptured = true
                            }
                            if (canShareForMovie) {
                                directMovieRamAddr = addr
                                directMovieRamSpan = byteCountLong
                                directMovieRamStride = stride
                                directMovieRamYyuv422 = yyuv422
                                directMovieRamRawGen = rawGeneration
                                directMovieRamGainSig = gainSig
                                directMovieRamFusedKey = sensor.fusedFrameStateKey(
                                    Exposure(tick, exposure.durationNanos.coerceAtLeast(1L), exposure.iso.coerceAtLeast(1), lens ?: DEFAULT_LENS),
                                )
                                directMovieRamSensor = sensor
                            }
                            cacheHits++
                            directRamFramesWritten++
                            return true
                        }
                    } else if (srcSeg != null) {
                        c.clear()
                    }
                }
            }
        }

        cacheMisses++
        // True zero-copy direct demosaic into guest RAM whenever DirectGuestRamPort & native SIMD
        // are available; directRamCache serves any same-frame LV1/ring repeats via direct RAM-to-RAM
        // copy (zero heap ByteArray bounce and zero double-demosaic!).
        if (consumePacked == null && memory is DirectGuestRamPort && allowNativeSimd && NativeIspSimdBridge.isAvailable) {
            val directDst = memory.sliceDirect(addr, byteCountLong, write = true)
            if (directDst != null) {
                AsyncPipelineFences.awaitScalerIfOverlapping(addr, byteCountLong)
                preserveActiveDirectMovieSourceIfOverlapping(memory, addr, byteCountLong)
                invalidateDirectRamCacheIfOverlapping(memory, addr, byteCountLong)
            }
            val ispWorker = if (asyncDirectEnabled && directDst != null &&
                colorPipeline?.hasObPivot != true &&
                (statsConfig == null || statsConfig.engine.histFramesUpdated > 0L)
            ) AsyncPipelineFences.ispThread() else null
            if (directDst != null && ispWorker != null && directDst.isAccessibleBy(ispWorker)) {
                val sameDims = !cropRect.zoomed && cropRect.offX == 0 && cropRect.offY == 0 && srcW == width && srcH == height
                val srcXMapCopy = ensureSrcXMap(width, srcW, cropRect.cropX, cropRect.cropW, cropRect.fitW, cropRect.offX, cropRect.offX + cropRect.fitW, sameDims)
                val needsCropSlice = cropRect.zoomed && (cropRect.cropY > 0 || cropRect.cropH < srcH)
                val cropSliceOffsetBytes = if (needsCropSlice) cropRect.cropY * srcW * (if (is16Bit) 2 else 1) else 0
                val cropSliceBytes = if (needsCropSlice) cropRect.cropH * srcW * (if (is16Bit) 2 else 1) else 0
                val capturedRaw = activeRaw
                val effectiveSrcH = if (needsCropSlice) cropRect.cropH else srcH
                val hasCcm = colorPipeline?.hasCcm == true
                val hasYuvMat = colorPipeline?.hasYuvMatrix == true
                val monoMode = colorPipeline?.monochromeMode == true
                val colorSnap = snapshotColorPipeline(colorPipeline)
                val ccmCopy = colorSnap?.ccm
                val yuvCopy = colorSnap?.yuv
                val lutRCopy = colorSnap?.toneLutR ?: LINEAR_TO_SRGB
                val lutGCopy = colorSnap?.toneLutG ?: LINEAR_TO_SRGB
                val lutBCopy = colorSnap?.toneLutB ?: LINEAR_TO_SRGB
                var flags = 0
                if (hasCcm) flags = flags or NativeIspSimdBridge.FLAG_HAS_CCM
                if (hasYuvMat) flags = flags or NativeIspSimdBridge.FLAG_HAS_YUV_MAT
                if (monoMode) flags = flags or NativeIspSimdBridge.FLAG_MONO_MODE
                if (peaking.enabled) flags = flags or NativeIspSimdBridge.FLAG_PEAKING
                if (yyuv422) flags = flags or NativeIspSimdBridge.FLAG_YYUV422
                val effectiveBl12 = if (is16Bit) exposure.blackLevel12.coerceIn(0, 4094) else 0
                if (effectiveBl12 > 0) {
                    flags = flags or ((effectiveBl12 and 0xFFF) shl NativeIspSimdBridge.FLAG_BLACK_LEVEL_SHIFT)
                }
                val cfgCopy = intArrayOf(
                    srcW, effectiveSrcH, if (is16Bit) 1 else 0, width, height, stride,
                    0, 0, cropRect.offX, cropRect.offY, cropRect.fitW, cropRect.fitH,
                    exposure.gainR1024, exposure.gainG1024, exposure.gainB1024, flags,
                    colorPipeline?.yuvShift ?: 10, peaking.effectiveThreshold,
                    (peaking.highlightY and 0xFF) or ((peaking.cb and 0xFF) shl 8) or ((peaking.cr and 0xFF) shl 16),
                    2,
                )
                val statsEng = statsConfig?.engine
                invalidateWrittenRings(memory, addr, byteCountLong)
                val dstRec = selectDirectRamSlotByAddr(memory, addr).also { c ->
                    c.memory = memory
                    c.addr = addr
                    c.uvAddr = -1L
                    c.stride = stride
                    c.span = byteCountLong
                    c.uvSpan = 0L
                    c.rawGeneration = rawGeneration
                    c.gainSignature = gainSig
                    c.srcW = srcW
                    c.srcH = srcH
                    c.is16Bit = is16Bit
                    c.dstW = width
                    c.dstH = height
                    c.isSemiPlanar = false
                    c.isNv12 = false
                    c.isYyuv422 = yyuv422
                    c.peakingCacheKey = peaking.cacheKey
                    c.cropCacheKey = cropKey
                    c.lastUsedSeq = ++directRamAccessSeq
                    c.spotsCaptured = false
                }
                if (canShareForMovie) {
                    directMovieRamAddr = addr
                    directMovieRamSpan = byteCountLong
                    directMovieRamStride = stride
                    directMovieRamYyuv422 = yyuv422
                    directMovieRamRawGen = rawGeneration
                    directMovieRamGainSig = gainSig
                    directMovieRamFusedKey = sensor.fusedFrameStateKey(
                        Exposure(tick, exposure.durationNanos.coerceAtLeast(1L), exposure.iso.coerceAtLeast(1), lens ?: DEFAULT_LENS),
                    )
                    directMovieRamSensor = sensor
                }
                memory.notifyDirectWrite(addr, byteCountLong)
                asyncIspActiveRaw = capturedRaw
                AsyncPipelineFences.submitIsp {
                    try {
                        val demosaicRaw = if (needsCropSlice) {
                            val slice = asyncCroppedRawA?.takeIf { it.size >= cropSliceBytes }
                                ?: ByteArray(cropSliceBytes).also { asyncCroppedRawA = it }
                            System.arraycopy(capturedRaw, cropSliceOffsetBytes, slice, 0, cropSliceBytes)
                            slice
                        } else {
                            capturedRaw
                        }
                        val histBuf = if (statsEng != null) asyncHistYrgbScratch else null
                        val stamped = NativeIspSimdBridge.demosaicYuvMtDirect(
                            raw = demosaicRaw,
                            yOrUyvyDst = directDst,
                            uvDst = MemorySegment.NULL,
                            srcXMap = srcXMapCopy,
                            ccm = ccmCopy,
                            lutR = lutRCopy,
                            lutG = lutGCopy,
                            lutB = lutBCopy,
                            lut3d16 = null,
                            yuvMat = yuvCopy,
                            histYrgb = histBuf,
                            outAfContrast = null,
                            cfg = cfgCopy,
                        )
                        check(stamped >= 0) { "Async demosaicYuvMtDirect failed: $stamped" }
                        if (statsEng != null && histBuf != null) {
                            statsEng.commitHistogramFromInterleaved(histBuf)
                        }
                        captureDirectRamSpots(dstRec, directDst, rowBytes, stride, height)
                        dstRec.spotsCaptured = true
                    } finally {
                        if (asyncIspActiveRaw === capturedRaw) asyncIspActiveRaw = null
                    }
                }
                activeStageProbe.setIspBackend(PipelineStage.BACKEND_CPU_SIMD)
                directRamFramesWritten++
                return true
            }
            if (directDst != null) AsyncPipelineFences.awaitIsp()
            if (directDst != null && tryNativeIspPipelineDirect(
                    raw = activeRaw,
                    srcW = srcW,
                    srcH = srcH,
                    is16Bit = is16Bit,
                    yOrUyvyDst = directDst,
                    uvDst = MemorySegment.NULL,
                    dstW = width,
                    dstH = height,
                    stride = stride,
                    isSemiPlanar = false,
                    isNv12 = false,
                    exposure = exposure,
                    statsEngine = statsConfig?.engine,
                    colorPipeline = colorPipeline,
                    peaking = peaking,
                    cropRect = cropRect,
                    yyuv422 = yyuv422,
                ) == NATIVE_ISP_DONE_COMPLETE
            ) {
                memory.notifyDirectWrite(addr, byteCountLong)
                invalidateWrittenRings(memory, addr, byteCountLong)
                selectDirectRamSlotByAddr(memory, addr).also { c ->
                    c.memory = memory
                    c.addr = addr
                    c.uvAddr = -1L
                    c.stride = stride
                    c.span = byteCountLong
                    c.uvSpan = 0L
                    c.rawGeneration = rawGeneration
                    c.gainSignature = gainSig
                    c.srcW = srcW
                    c.srcH = srcH
                    c.is16Bit = is16Bit
                    c.dstW = width
                    c.dstH = height
                    c.isSemiPlanar = false
                    c.isNv12 = false
                    c.isYyuv422 = yyuv422
                    c.peakingCacheKey = peaking.cacheKey
                    c.cropCacheKey = cropKey
                    c.lastUsedSeq = ++directRamAccessSeq
                    captureDirectRamSpots(c, directDst, rowBytes, stride, height)
                    c.spotsCaptured = true
                }
                if (canShareForMovie) {
                    directMovieRamAddr = addr
                    directMovieRamSpan = byteCountLong
                    directMovieRamStride = stride
                    directMovieRamYyuv422 = yyuv422
                    directMovieRamRawGen = rawGeneration
                    directMovieRamGainSig = gainSig
                    directMovieRamFusedKey = sensor.fusedFrameStateKey(
                        Exposure(tick, exposure.durationNanos.coerceAtLeast(1L), exposure.iso.coerceAtLeast(1), lens ?: DEFAULT_LENS),
                    )
                    directMovieRamSensor = sensor
                }
                activeStageProbe.setIspBackend(PipelineStage.BACKEND_CPU_SIMD)
                directRamFramesWritten++
                return true
            }
        }
        val slot = selectSlotForFill(width, height, stride, false, false, yyuv422, cropKey)
        val frameBytes = slot.yuvBytes?.takeIf { it.size >= byteCount }
            ?: ByteArray(byteCount).also { slot.yuvBytes = it }

        val nativeStatus = tryNativeIspPipeline(
            raw = activeRaw,
            srcW = srcW,
            srcH = srcH,
            is16Bit = is16Bit,
            yOrUyvyDst = frameBytes,
            uvDst = null,
            dstW = width,
            dstH = height,
            stride = stride,
            isSemiPlanar = false,
            isNv12 = false,
            exposure = exposure,
            statsEngine = statsConfig?.engine,
            colorPipeline = colorPipeline,
            peaking = peaking,
            cropRect = cropRect,
            yyuv422 = yyuv422,
        )
        if (nativeStatus == NATIVE_ISP_NONE) {
            activeStageProbe.setIspBackend(PipelineStage.BACKEND_CPU_KOTLIN)
            demosaicBayerToUyvy(activeRaw, srcW, srcH, is16Bit, frameBytes, width, height, stride, exposure, statsConfig?.engine, colorPipeline, cropRect)
            if (peaking.enabled) {
                MfAssistPeakingFilter.applyPackedUyvy(frameBytes, width, height, stride, peaking)
            }
        } else {
            activeStageProbe.setIspBackend(PipelineStage.BACKEND_CPU_SIMD)
        }
        if (yyuv422 && nativeStatus != NATIVE_ISP_DONE_COMPLETE) {
            // DAT s5:0x025a7658 / 0x025a7770..94: LV Ch0 (0xFFF72000) packed Face/Eye-AF ring
            // uses YYUV422 [Y0, Y1, Cb, Cr] (luma at (x>>1)*4 + (x&1)), swizzled from [U, Y0, V, Y1].
            for (y in 0 until height) {
                val rowOff = y * stride
                var off = rowOff
                val end = rowOff + rowBytes
                while (off + 3 < end) {
                    val u = frameBytes[off]
                    val y0 = frameBytes[off + 1]
                    val v = frameBytes[off + 2]
                    val y1 = frameBytes[off + 3]
                    frameBytes[off] = y0
                    frameBytes[off + 1] = y1
                    frameBytes[off + 2] = u
                    frameBytes[off + 3] = v
                    off += 4
                }
            }
        }
        slot.rawGeneration = rawGeneration
        slot.gainSignature = gainSig
        slot.srcW = srcW
        slot.srcH = srcH
        slot.is16Bit = is16Bit
        slot.dstW = width
        slot.dstH = height
        slot.stride = stride
        slot.isSemiPlanar = false
        slot.isNv12 = false
        slot.isYyuv422 = yyuv422
        slot.peakingCacheKey = peaking.cacheKey
        slot.cropCacheKey = cropKey
        slot.fusedStateKey = -1L
        slot.contentVersion = ++nextSlotContentVersion
        slot.lastUsedSeq = ++slotAccessSeq

        deliver(frameBytes, slot.contentVersion)
        return true
    }

    /**
     * Renders the active optically-filtered CMOS frame into a STILL capture UYVY422 DMA buffer
     * (e.g. `RECC_S` `0xFFF82000` output buffer at `0xFFF82070/74`).
     *
     * Demosaics the native sensor frame once into a compact UYVY source image and scales rows in
     * bounded strips so even full-resolution 100MP capture buffers complete rapidly without large
     * intermediate allocations.
     */
    fun renderOpticalUyvyToDma(
        tick: Long,
        addr: Long,
        width: Int,
        height: Int,
        stride: Int,
        sensor: SensorPort?,
        memory: DmaMemory?,
        lens: LensParameters?,
        exposure: ExposureParams = DEFAULT_EXPOSURE_PARAMS,
        colorPipeline: IspColorPipeline? = null,
        cropFactor: Double = 1.0,
        stillReadout: IspStillReadout? = null,
        firstRow: Int = 0,
        frameHeight: Int = height,
        yyuv422: Boolean = true,
    ): Boolean {
        if ((sensor == null && stillReadout == null) || memory == null) return false
        if (addr == 0L || width < 2 || (width and 1) != 0 || height < 1 || stride < width * 2) return false
        if (firstRow < 0 || frameHeight < height || firstRow > frameHeight - height) return false
        AsyncPipelineFences.awaitIsp()
        val stripAddr = addr + firstRow.toLong() * stride
        val byteCountLong = (height - 1).toLong() * stride.toLong() + width.toLong() * 2L
        if (byteCountLong !in 1L..MAX_STILL_FRAME_BYTES || stripAddr !in 0L..((1L shl 34) - byteCountLong)) return false
        try {
            memory.check(stripAddr, byteCountLong, true)
        } catch (_: IllegalArgumentException) {
            return false
        }

        // Fast GPU-resident fused still path (Optics -> CMOS Bayer -> ISP Demosaic + Aspect/35mm Crop -> packed 4:2:2).
        // Skipped when a latched IspStillReadout is active so 102MP YC, RAW, and JPEG stay 100% consistent.
        val fusedOutFormat = if (yyuv422) LiveViewIspFusionRequest.FMT_YYUV422 else LiveViewIspFusionRequest.FMT_UYVY422
        if (stillReadout == null && sensor != null) {
            val defaultCrop = computeStillCrop(DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, width, frameHeight, cropFactor)
            val fusedBaseReq = buildFusedIspRequest(
                tick = tick,
                dstW = width,
                dstH = height,
                stride = stride,
                outputFormat = fusedOutFormat,
                lens = lens,
                peaking = MfAssistPeakingFilter.DISABLED,
                exposure = exposure,
                colorPipeline = colorPipeline,
            )
            val directStillLimitBytes = 16L * 1024L * 1024L
            if (height == frameHeight && height >= 2 && byteCountLong <= directStillLimitBytes && height.toLong() * stride.toLong() <= directStillLimitBytes) {
                val directReq = LiveViewIspFusionRequest(
                    exposure = fusedBaseReq.exposure,
                    dstWidth = width,
                    dstHeight = height,
                    dstStrideBytes = stride,
                    outputFormat = fusedOutFormat,
                    flags = fusedBaseReq.flags or LiveViewIspFusionRequest.FLAG_SRC_CROP,
                    offX = defaultCrop[0],
                    offY = defaultCrop[1],
                    fitW = defaultCrop[2],
                    fitH = defaultCrop[3],
                    gainR1024 = fusedBaseReq.gainR1024,
                    gainG1024 = fusedBaseReq.gainG1024,
                    gainB1024 = fusedBaseReq.gainB1024,
                    yuvShift = fusedBaseReq.yuvShift,
                    ccm = fusedBaseReq.ccm,
                    yuvMat = fusedBaseReq.yuvMat,
                    lutR = fusedBaseReq.lutR,
                    lutG = fusedBaseReq.lutG,
                    lutB = fusedBaseReq.lutB,
                    blackLevel12 = fusedBaseReq.blackLevel12,
                )
                val gpuUyvy = ByteArray(height * stride)
                if (sensor.tryExposeStillUyvy(directReq, gpuUyvy)) {
                    writeStrided2D(memory, addr, gpuUyvy, width * 2, stride, height)
                    stillFusedFrames++
                    return true
                }
            } else if (defaultCrop[2] >= 2 && defaultCrop[3] >= 2) {
                // Large still buffer (e.g. 102MP 11648x8736): fuse Optics + Bayer + ISP Demosaic + Crop at native
                // cropped sensor resolution on GPU (< 1.2 MiB), then stream-upscale in bounded strips to guest RAM.
                val cropW = defaultCrop[2]
                val cropH = defaultCrop[3]
                val cropStride = cropW * 2
                val cropReq = LiveViewIspFusionRequest(
                    exposure = fusedBaseReq.exposure,
                    dstWidth = cropW,
                    dstHeight = cropH,
                    dstStrideBytes = cropStride,
                    outputFormat = fusedOutFormat,
                    flags = fusedBaseReq.flags or LiveViewIspFusionRequest.FLAG_SRC_CROP,
                    offX = defaultCrop[0],
                    offY = defaultCrop[1],
                    fitW = cropW,
                    fitH = cropH,
                    gainR1024 = fusedBaseReq.gainR1024,
                    gainG1024 = fusedBaseReq.gainG1024,
                    gainB1024 = fusedBaseReq.gainB1024,
                    yuvShift = fusedBaseReq.yuvShift,
                    ccm = fusedBaseReq.ccm,
                    yuvMat = fusedBaseReq.yuvMat,
                    lutR = fusedBaseReq.lutR,
                    lutG = fusedBaseReq.lutG,
                    lutB = fusedBaseReq.lutB,
                    blackLevel12 = fusedBaseReq.blackLevel12,
                )
                val croppedUyvy = ByteArray(cropH * cropStride)
                if (sensor.tryExposeStillUyvy(cropReq, croppedUyvy)) {
                    upscaleUyvyToDma(
                        srcUyvy = croppedUyvy,
                        srcW = cropW,
                        srcH = cropH,
                        srcStride = cropStride,
                        cropOffX = 0,
                        cropOffY = 0,
                        cropW = cropW,
                        cropH = cropH,
                        width = width,
                        height = height,
                        stride = stride,
                        memory = memory,
                        addr = stripAddr,
                        firstRow = firstRow,
                        frameHeight = frameHeight,
                    )
                    stillFusedFrames++
                    return true
                }
            }
        }

        val effectiveExposure = if (stillReadout != null) {
            exposure.copy(
                gainR1024 = stillReadout.gainR1024,
                gainG1024 = stillReadout.gainG1024,
                gainB1024 = stillReadout.gainB1024,
            )
        } else {
            exposure
        }
        val colorSignature = colorPipeline?.signature ?: 0L
        val bayerFingerprint = if (stillReadout != null) fingerprintBayerBuffer(stillReadout.bayerSamples()) else 0L
        val cachedStrip = if (stillReadout != null) {
            stillStripCache?.takeIf {
                it.tick == stillReadout.tick &&
                    it.width == stillReadout.width &&
                    it.height == stillReadout.height &&
                    it.gainR1024 == effectiveExposure.gainR1024 &&
                    it.gainG1024 == effectiveExposure.gainG1024 &&
                    it.gainB1024 == effectiveExposure.gainB1024 &&
                    it.blackLevel12 == effectiveExposure.blackLevel12 &&
                    it.durationNanos == effectiveExposure.durationNanos &&
                    it.iso == effectiveExposure.iso &&
                    it.colorSignature == colorSignature &&
                    it.bayerFingerprint == bayerFingerprint &&
                    it.isYyuv422 == yyuv422
            }
        } else null

        val srcW: Int
        val srcH: Int
        val srcStride: Int
        val srcUyvy: ByteArray
        if (cachedStrip != null) {
            stillStripCacheHits++
            srcW = cachedStrip.srcW
            srcH = cachedStrip.srcH
            srcStride = cachedStrip.srcStride
            srcUyvy = cachedStrip.srcUyvy
        } else {
            val rawCapacity = maxOf(
                DEFAULT_SENSOR_WIDTH * DEFAULT_SENSOR_HEIGHT * 2,
                stillReadout?.let { it.width * it.height * 2 } ?: 0,
            )
            val rawBytes = rawSensorScratch?.takeIf { it.size >= rawCapacity }
                ?: ByteArray(rawCapacity).also { rawSensorScratch = it }
            val rawBuf = ByteBuffer.wrap(rawBytes).order(ByteOrder.LITTLE_ENDIAN)
            val exposedBytes = try {
                stillReadout?.copyBayerTo(rawBuf) ?: checkNotNull(sensor).exposeStill(
                    Exposure(
                        tick,
                        exposure.durationNanos.coerceAtLeast(1L),
                        exposure.iso.coerceAtLeast(1),
                        lens ?: DEFAULT_LENS,
                    ),
                    rawBuf,
                )
            } catch (_: IllegalStateException) {
                return false
            }
            if (exposedBytes <= 0) return false

            val dims = when {
                stillReadout != null && exposedBytes == stillReadout.width * stillReadout.height * 2 ->
                    Triple(stillReadout.width, stillReadout.height, true)
                stillReadout != null && exposedBytes == stillReadout.width * stillReadout.height ->
                    Triple(stillReadout.width, stillReadout.height, false)
                exposedBytes == DEFAULT_SENSOR_WIDTH * DEFAULT_SENSOR_HEIGHT * 2 ->
                    Triple(DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, true)
                exposedBytes == DEFAULT_SENSOR_WIDTH * DEFAULT_SENSOR_HEIGHT ->
                    Triple(DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, false)
                exposedBytes == width * height * 2 -> Triple(width, height, true)
                exposedBytes == width * height -> Triple(width, height, false)
                else -> return false
            }
            srcW = dims.first
            srcH = dims.second
            val is16Bit = dims.third
            srcStride = srcW * 2
            srcUyvy = ByteArray(srcH * srcStride)
            val nativeStillStatus = tryNativeIspPipeline(
                raw = rawBytes,
                srcW = srcW,
                srcH = srcH,
                is16Bit = is16Bit,
                yOrUyvyDst = srcUyvy,
                uvDst = null,
                dstW = srcW,
                dstH = srcH,
                stride = srcStride,
                isSemiPlanar = false,
                isNv12 = false,
                exposure = effectiveExposure,
                statsEngine = null,
                colorPipeline = colorPipeline,
                peaking = MfAssistPeakingFilter.DISABLED,
                yyuv422 = yyuv422,
            )
            if (nativeStillStatus == NATIVE_ISP_NONE) {
                demosaicBayerToUyvy(
                    raw = rawBytes,
                    srcW = srcW,
                    srcH = srcH,
                    is16Bit = is16Bit,
                    dst = srcUyvy,
                    dstW = srcW,
                    dstH = srcH,
                    stride = srcStride,
                    exposure = effectiveExposure,
                    colorPipeline = colorPipeline,
                )
                if (yyuv422) {
                    var off = 0
                    val end = srcUyvy.size - 3
                    while (off <= end) {
                        val u = srcUyvy[off]
                        val y0 = srcUyvy[off + 1]
                        val v = srcUyvy[off + 2]
                        val y1 = srcUyvy[off + 3]
                        srcUyvy[off] = y0
                        srcUyvy[off + 1] = y1
                        srcUyvy[off + 2] = u
                        srcUyvy[off + 3] = v
                        off += 4
                    }
                }
            }
        }
        // Cache demosaiced packed 4:2:2 across multi-strip RECC_S passes of the same still readout,
        // and release immediately on the final strip so 0 bytes stay pinned after capture.
        if (stillReadout != null && firstRow + height < frameHeight) {
            stillStripCache = StillStripCache(
                tick = stillReadout.tick,
                width = stillReadout.width,
                height = stillReadout.height,
                gainR1024 = effectiveExposure.gainR1024,
                gainG1024 = effectiveExposure.gainG1024,
                gainB1024 = effectiveExposure.gainB1024,
                blackLevel12 = effectiveExposure.blackLevel12,
                durationNanos = effectiveExposure.durationNanos,
                iso = effectiveExposure.iso,
                colorSignature = colorSignature,
                bayerFingerprint = bayerFingerprint,
                isYyuv422 = yyuv422,
                srcW = srcW,
                srcH = srcH,
                srcStride = srcStride,
                srcUyvy = srcUyvy,
            )
        } else {
            stillStripCache = null
        }

        // Aspect-preserving center crop matching output aspect ratio (zero anamorphic stretch),
        // with optional 35mm format center-crop magnification when cropFactor > 1.0 (BUG-V3-2-3 / BUG-V3-2-5).
        val (cropOffX, cropOffY, cropW, cropH) = computeStillCrop(srcW, srcH, width, frameHeight, cropFactor)
        upscaleUyvyToDma(
            srcUyvy = srcUyvy,
            srcW = srcW,
            srcH = srcH,
            srcStride = srcStride,
            cropOffX = cropOffX,
            cropOffY = cropOffY,
            cropW = cropW,
            cropH = cropH,
            width = width,
            height = height,
            stride = stride,
            memory = memory,
            addr = stripAddr,
            firstRow = firstRow,
            frameHeight = frameHeight,
        )
        return true
    }

    private fun fingerprintBayerBuffer(buf: ByteBuffer): Long {
        val len = buf.remaining()
        val pos = buf.position()
        var h = 0xcbf29ce484222325uL.toLong() xor len.toLong()
        if (len > 0) {
            val samples = minOf(len, 16)
            val step = maxOf(1, len / samples)
            var i = 0
            while (i < len) {
                h = (h xor (buf.get(pos + i).toLong() and 0xFFL)) * 0x100000001b3L
                i += step
            }
            h = (h xor (buf.get(pos + len - 1).toLong() and 0xFFL)) * 0x100000001b3L
        }
        return h
    }

    /**
     * Upscales a cropped UYVY422 source region to `(width, height)` with row pitch [stride]
     * and writes directly to guest RAM. Deduplicates consecutive destination rows sharing the
     * same source row `sy` (e.g. ~15x fewer row expansions for 102MP 11664x8764) and uses
     * zero-copy `MemorySegment.copy` when [memory] implements [DirectGuestRamPort].
     */
    private fun upscaleUyvyToDma(
        srcUyvy: ByteArray,
        srcW: Int,
        srcH: Int,
        srcStride: Int,
        cropOffX: Int,
        cropOffY: Int,
        cropW: Int,
        cropH: Int,
        width: Int,
        height: Int,
        stride: Int,
        memory: DmaMemory,
        addr: Long,
        firstRow: Int,
        frameHeight: Int,
    ) {
        val pairCount = width ushr 1
        val cropPairCount = (cropW ushr 1).coerceAtLeast(1)
        val cropPairOff = cropOffX ushr 1
        val maxSrcPair = ((srcW ushr 1) - 1).coerceAtLeast(0)
        val xPairMap = IntArray(pairCount) { px ->
            val sp = (cropPairOff + ((px.toLong() * cropPairCount) / pairCount).toInt()).coerceIn(0, maxSrcPair)
            sp shl 2
        }

        val rowBuf = ByteArray(stride)
        val srcSeg = MemorySegment.ofArray(srcUyvy)
        val rowSeg = MemorySegment.ofArray(rowBuf)
        val activeRowBytes = width * 2
        val totalBytes = (height - 1).toLong() * stride.toLong() + activeRowBytes.toLong()

        fun expandSourceRow(sy: Int) {
            val srcRowOff = sy.toLong() * srcStride.toLong()
            var p = 0
            while (p < pairCount) {
                val word = srcSeg.get(ValueLayout.JAVA_INT_UNALIGNED, srcRowOff + xPairMap[p].toLong())
                rowSeg.set(ValueLayout.JAVA_INT_UNALIGNED, (p shl 2).toLong(), word)
                p++
            }
        }

        val directPort = memory as? DirectGuestRamPort
        val directDst = directPort?.sliceDirect(addr, totalBytes, write = true)
        if (directPort != null && directDst != null) {
            if (allowNativeSimd && NativeIspSimdBridge.isStillUpscaleAvailable &&
                NativeIspSimdBridge.upscaleYyuv422StripMt(
                    src = srcUyvy,
                    srcW = srcW,
                    srcH = srcH,
                    srcStride = srcStride,
                    cropOffX = cropOffX,
                    cropOffY = cropOffY,
                    cropW = cropW,
                    cropH = cropH,
                    dst = directDst,
                    dstW = width,
                    dstH = height,
                    dstStride = stride,
                    firstRow = firstRow,
                    frameH = frameHeight,
                )
            ) {
                directPort.notifyDirectWrite(addr, totalBytes)
                return
            }
            var lastSy = -1
            var dstOffset = 0L
            val lastRowIdx = height - 1
            for (dstY in 0 until height) {
                val sy = (cropOffY + (((firstRow + dstY).toLong() * cropH) / frameHeight).toInt()).coerceIn(0, srcH - 1)
                if (sy != lastSy) {
                    expandSourceRow(sy)
                    lastSy = sy
                }
                val copyBytes = if (dstY == lastRowIdx) activeRowBytes.toLong() else stride.toLong()
                MemorySegment.copy(rowSeg, 0L, directDst, dstOffset, copyBytes)
                dstOffset += stride.toLong()
            }
            directPort.notifyDirectWrite(addr, totalBytes)
            return
        }

        val maxStripRows = (STILL_STRIP_MAX_BYTES / stride).coerceIn(1, height)
        val stripBuf = ByteArray(maxStripRows * stride)
        var lastSy = -1
        var y = 0
        while (y < height) {
            val rows = minOf(maxStripRows, height - y)
            for (r in 0 until rows) {
                val dstY = y + r
                val sy = (cropOffY + (((firstRow + dstY).toLong() * cropH) / frameHeight).toInt()).coerceIn(0, srcH - 1)
                if (sy != lastSy) {
                    expandSourceRow(sy)
                    lastSy = sy
                }
                System.arraycopy(rowBuf, 0, stripBuf, r * stride, stride)
            }
            val chunkBytes = if (y + rows == height) {
                (rows - 1) * stride + activeRowBytes
            } else {
                rows * stride
            }
            memory.write(addr + y.toLong() * stride.toLong(), ByteBuffer.wrap(stripBuf, 0, chunkBytes))
            y += rows
        }
    }

    private fun pumpSemiPlanarYuv(
        tick: Long,
        yAddr: Long,
        uvAddr: Long,
        strideLong: Long,
        width: Int,
        height: Int,
        ctrl: Long,
        sensor: SensorPort,
        memory: DmaMemory,
        lens: LensParameters?,
        peaking: MfAssistPeakingFilter.PeakingConfig,
        exposure: ExposureParams,
        statsConfig: StatsConfig?,
        colorPipeline: IspColorPipeline?,
        cropZoom: CropZoom = CropZoom.FULL_FRAME,
    ): Boolean {
        if (strideLong !in width.toLong()..MAX_STRIDE_BYTES) return false
        val stride = strideLong.toInt()
        val subsamplingMode = ((ctrl ushr 20) and 0x3L).toInt()
        val isNv12 = subsamplingMode == 1 && height >= 2 && height % 2 == 0
        val uvHeight = if (isNv12) height / 2 else height

        val yByteCountLong = (height - 1).toLong() * strideLong + width.toLong()
        val uvByteCountLong = (uvHeight - 1).toLong() * strideLong + width.toLong()
        if (yByteCountLong !in 1L..MAX_FRAME_BYTES || uvByteCountLong !in 1L..MAX_FRAME_BYTES) return false
        val yByteCount = yByteCountLong.toInt()
        val uvByteCount = uvByteCountLong.toInt()

        try {
            memory.check(yAddr, yByteCountLong, true)
            memory.check(uvAddr, uvByteCountLong, true)
        } catch (_: IllegalArgumentException) {
            return false
        }

        // GPU-Resident Optics -> CMOS -> ISP Demosaic [+ GPU ISP Stats Reduction] Fusion fast path (NV16/NV12)
        val baseCropSpec = if (cropZoom.letterboxFitHeight > 0) {
            CropZoom(letterboxFitHeight = cropZoom.letterboxFitHeight)
        } else {
            CropZoom.FULL_FRAME
        }
        if (statsConfig == null || sensor.supportsFusedIspStats()) {
            val baseViewRect = resolveCropRect(DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, width, height, baseCropSpec)
            val cropRect = if (cropZoom.isZoomed) resolveCropRect(DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, width, height, cropZoom) else baseViewRect
            if (!(cropRect.zoomed && (cropRect.offY > 0 || cropRect.fitH < height))) {
            val cropKey = cropRect.cacheKey
            val gainSig = exposure.gainSignature xor (colorPipeline?.signature ?: 0L)
            val fusedExposure = Exposure(
                startTick = tick,
                durationNanos = exposure.durationNanos.coerceAtLeast(1L),
                iso = exposure.iso.coerceAtLeast(1),
                lens = lens ?: DEFAULT_LENS,
            )
            val fusedKey = sensor.fusedFrameStateKey(fusedExposure)
            val statsUpToDate = statsConfig == null || (
                fusedKey >= 0L &&
                    lastAeFusedKey == fusedKey &&
                    lastStatsConfig == statsConfig &&
                    isStatsCropUpToDate(baseViewRect.cacheKey) &&
                    statsConfig.engine.aeFramesUpdated > 0L &&
                    statsConfig.engine.histFramesUpdated > 0L
                )
            if (fusedKey >= 0L && statsUpToDate) {
                val fusedHit = findCachedFusedSlot(
                    fusedKey = fusedKey,
                    gainSig = gainSig,
                    dstW = width,
                    dstH = height,
                    stride = stride,
                    isSemiPlanar = true,
                    isNv12 = isNv12,
                    isYyuv422 = false,
                    peakingCacheKey = peaking.cacheKey,
                    cropCacheKey = cropKey,
                    yByteCount = yByteCount,
                    uvByteCount = uvByteCount,
                )
                if (fusedHit != null) {
                    cacheHits++
                    writeStrided2D(memory, yAddr, checkNotNull(fusedHit.yuvBytes), width, stride, height, fusedHit.contentVersion)
                    writeStrided2D(memory, uvAddr, checkNotNull(fusedHit.uvBytes), width, stride, uvHeight, fusedHit.contentVersion)
                    return true
                }
            }
            val slot = selectSlotForFill(width, height, stride, true, isNv12, false, cropKey)
            val yBytes = slot.yuvBytes?.takeIf { it.size >= yByteCount }
                ?: ByteArray(yByteCount).also { slot.yuvBytes = it }
            val uvBytes = slot.uvBytes?.takeIf { it.size >= uvByteCount }
                ?: ByteArray(uvByteCount).also { slot.uvBytes = it }
            val statsReq = if (statsUpToDate) {
                null
            } else {
                buildFusedStatsRequest(DEFAULT_SENSOR_WIDTH, DEFAULT_SENSOR_HEIGHT, statsConfig, baseViewRect)
            }
            val fusedReq = buildFusedIspRequest(
                tick = tick,
                dstW = width,
                dstH = height,
                stride = stride,
                outputFormat = if (isNv12) LiveViewIspFusionRequest.FMT_NV12 else LiveViewIspFusionRequest.FMT_NV16,
                lens = lens,
                peaking = peaking,
                exposure = exposure,
                colorPipeline = colorPipeline,
                cropRect = cropRect,
                statsRequest = statsReq,
                outStatsWords = if (statsReq != null) fusedStatsScratch else null,
                asyncAllowed = asyncDirectEnabled,
            )
            if (sensor.tryExposeFusedIspYuv(fusedReq, yBytes, uvBytes) && (statsReq == null || fusedReq.statsProduced)) {
                activeStageProbe.setIspBackend(PipelineStage.BACKEND_VULKAN_GPU)
                gpuFusedIspFrames++
                cacheMisses++
                rawGeneration++
                if (statsConfig != null && statsReq != null) {
                    ingestFusedGpuStats(statsConfig, statsReq, fusedReq.statsGpuMs, baseViewRect, fusedKey)
                    lastAeFusedKey = fusedKey
                }
                slot.rawGeneration = rawGeneration
                slot.gainSignature = gainSig
                slot.srcW = DEFAULT_SENSOR_WIDTH
                slot.srcH = DEFAULT_SENSOR_HEIGHT
                slot.is16Bit = true
                slot.dstW = width
                slot.dstH = height
                slot.stride = stride
                slot.isSemiPlanar = true
                slot.isNv12 = isNv12
                slot.isYyuv422 = false
                slot.peakingCacheKey = peaking.cacheKey
                slot.cropCacheKey = cropKey
                slot.fusedStateKey = fusedKey
                slot.contentVersion = ++nextSlotContentVersion
                slot.lastUsedSeq = ++slotAccessSeq
                writeStrided2D(memory, yAddr, yBytes, width, stride, height, slot.contentVersion)
                writeStrided2D(memory, uvAddr, uvBytes, width, stride, uvHeight, slot.contentVersion)
                return true
            }
            }
        }

        if (!exposeSensor(tick, width, height, sensor, lens, exposure)) return false
        val rawBytes = rawSensorScratch
        val exposedBytes = lastExposedBytes
        val srcW = lastExposedSrcW
        val srcH = lastExposedSrcH
        val is16Bit = lastExposedIs16Bit

        val activeRaw = updateRawGeneration(sensor, rawBytes, exposedBytes, srcW, srcH, is16Bit)
        val baseViewRect = resolveCropRect(srcW, srcH, width, height, baseCropSpec)
        maybeUpdateAeStats(activeRaw, srcW, srcH, is16Bit, statsConfig, baseViewRect)
        val cropRect = if (cropZoom.isZoomed) resolveCropRect(srcW, srcH, width, height, cropZoom) else baseViewRect
        val cropKey = cropRect.cacheKey
        val gainSig = exposure.gainSignature xor (colorPipeline?.signature ?: 0L)
        val hit = findCachedSlot(gainSig, srcW, srcH, is16Bit, width, height, stride, true, isNv12, false, peaking.cacheKey, cropKey, yByteCount, uvByteCount)
        if (hit != null && (statsConfig == null || statsConfig.engine.histFramesUpdated > 0L)) {
            cacheHits++
            writeStrided2D(memory, yAddr, checkNotNull(hit.yuvBytes), width, stride, height, hit.contentVersion)
            writeStrided2D(memory, uvAddr, checkNotNull(hit.uvBytes), width, stride, uvHeight, hit.contentVersion)
            return true
        }

        if (memory is DirectGuestRamPort && (statsConfig == null || statsConfig.engine.histFramesUpdated > 0L)) {
            var matched: DirectRamCacheRecord? = null
            for (c in directRamCacheSlots) {
                if (
                    c.memory === memory &&
                    c.addr >= 0L &&
                    c.uvAddr >= 0L &&
                    c.isSemiPlanar &&
                    c.isNv12 == isNv12 &&
                    c.rawGeneration == rawGeneration &&
                    c.gainSignature == gainSig &&
                    c.srcW == srcW &&
                    c.srcH == srcH &&
                    c.is16Bit == is16Bit &&
                    c.dstW == width &&
                    c.dstH == height &&
                    c.peakingCacheKey == peaking.cacheKey &&
                    c.cropCacheKey == cropKey
                ) {
                    if (yAddr == c.addr && uvAddr == c.uvAddr && stride == c.stride) {
                        val existingY = memory.sliceDirect(yAddr, yByteCountLong, write = false)
                        val existingUv = memory.sliceDirect(uvAddr, uvByteCountLong, write = false)
                        if (existingY != null && existingUv != null &&
                            verifyDirectRamSpots(c, existingY, width, stride, height) &&
                            verifyDirectRamUvSpots(c, existingUv, width, stride, uvHeight)
                        ) {
                            c.lastUsedSeq = ++directRamAccessSeq
                            cacheHits++
                            directRamFramesWritten++
                            redundantRingCopiesSkipped++
                            return true
                        } else {
                            c.clear()
                            continue
                        }
                    }
                    if (matched == null || c.stride == stride) matched = c
                }
            }
            val c = matched
            if (c != null) {
                val disjointY = (yAddr + yByteCountLong <= c.addr) || (c.addr + c.span <= yAddr)
                val disjointUv = (uvAddr + uvByteCountLong <= c.uvAddr) || (c.uvAddr + c.uvSpan <= uvAddr)
                if (disjointY && disjointUv) {
                    val srcY = memory.sliceDirect(c.addr, c.span, write = false)
                    val dstY = memory.sliceDirect(yAddr, yByteCountLong, write = true)
                    val srcUv = memory.sliceDirect(c.uvAddr, c.uvSpan, write = false)
                    val dstUv = memory.sliceDirect(uvAddr, uvByteCountLong, write = true)
                    if (srcY != null && dstY != null && srcUv != null && dstUv != null &&
                        verifyDirectRamSpots(c, srcY, width, c.stride, height) &&
                        verifyDirectRamUvSpots(c, srcUv, width, c.stride, uvHeight)
                    ) {
                        val copied = if (c.stride == width && stride == width && yByteCountLong <= 4_194_304L) {
                            MemorySegment.copy(srcY, 0L, dstY, 0L, yByteCountLong)
                            MemorySegment.copy(srcUv, 0L, dstUv, 0L, uvByteCountLong)
                            true
                        } else {
                            NativeIspSimdBridge.copyStrided2dExDirect(srcY, c.stride, dstY, stride, width, height, 0) &&
                                NativeIspSimdBridge.copyStrided2dExDirect(srcUv, c.stride, dstUv, stride, width, uvHeight, 0)
                        }
                        if (copied) {
                            c.lastUsedSeq = ++directRamAccessSeq
                            invalidateDirectRamCacheIfOverlapping(memory, yAddr, yByteCountLong)
                            invalidateDirectRamCacheIfOverlapping(memory, uvAddr, uvByteCountLong)
                            memory.notifyDirectWrite(yAddr, yByteCountLong)
                            memory.notifyDirectWrite(uvAddr, uvByteCountLong)
                            invalidateWrittenRings(memory, yAddr, yByteCountLong)
                            invalidateWrittenRings(memory, uvAddr, uvByteCountLong)
                            selectDirectRamSlotByAddr(memory, yAddr, uvAddr).also { dstRec ->
                                dstRec.memory = memory
                                dstRec.addr = yAddr
                                dstRec.uvAddr = uvAddr
                                dstRec.stride = stride
                                dstRec.span = yByteCountLong
                                dstRec.uvSpan = uvByteCountLong
                                dstRec.rawGeneration = rawGeneration
                                dstRec.gainSignature = gainSig
                                dstRec.srcW = srcW
                                dstRec.srcH = srcH
                                dstRec.is16Bit = is16Bit
                                dstRec.dstW = width
                                dstRec.dstH = height
                                dstRec.isSemiPlanar = true
                                dstRec.isNv12 = isNv12
                                dstRec.isYyuv422 = false
                                dstRec.peakingCacheKey = peaking.cacheKey
                                dstRec.cropCacheKey = cropKey
                                dstRec.lastUsedSeq = ++directRamAccessSeq
                                captureDirectRamSpots(dstRec, dstY, width, stride, height)
                                captureDirectRamUvSpots(dstRec, dstUv, width, stride, uvHeight)
                                dstRec.spotsCaptured = true
                            }
                            cacheHits++
                            directRamFramesWritten++
                            return true
                        }
                    } else if (srcY != null && srcUv != null) {
                        c.clear()
                    }
                }
            }
        }

        cacheMisses++
        if (memory is DirectGuestRamPort && allowNativeSimd && NativeIspSimdBridge.isAvailable) {
            val directY = memory.sliceDirect(yAddr, yByteCountLong, write = true)
            val directUv = memory.sliceDirect(uvAddr, uvByteCountLong, write = true)
            if (directY != null && directUv != null) {
                invalidateDirectRamCacheIfOverlapping(memory, yAddr, yByteCountLong)
                invalidateDirectRamCacheIfOverlapping(memory, uvAddr, uvByteCountLong)
            }
            if (directY != null && directUv != null && tryNativeIspPipelineDirect(
                    raw = activeRaw,
                    srcW = srcW,
                    srcH = srcH,
                    is16Bit = is16Bit,
                    yOrUyvyDst = directY,
                    uvDst = directUv,
                    dstW = width,
                    dstH = height,
                    stride = stride,
                    isSemiPlanar = true,
                    isNv12 = isNv12,
                    exposure = exposure,
                    statsEngine = statsConfig?.engine,
                    colorPipeline = colorPipeline,
                    peaking = peaking,
                    cropRect = cropRect,
                ) == NATIVE_ISP_DONE_COMPLETE
            ) {
                memory.notifyDirectWrite(yAddr, yByteCountLong)
                memory.notifyDirectWrite(uvAddr, uvByteCountLong)
                invalidateWrittenRings(memory, yAddr, yByteCountLong)
                invalidateWrittenRings(memory, uvAddr, uvByteCountLong)
                selectDirectRamSlotByAddr(memory, yAddr, uvAddr).also { c ->
                    c.memory = memory
                    c.addr = yAddr
                    c.uvAddr = uvAddr
                    c.stride = stride
                    c.span = yByteCountLong
                    c.uvSpan = uvByteCountLong
                    c.rawGeneration = rawGeneration
                    c.gainSignature = gainSig
                    c.srcW = srcW
                    c.srcH = srcH
                    c.is16Bit = is16Bit
                    c.dstW = width
                    c.dstH = height
                    c.isSemiPlanar = true
                    c.isNv12 = isNv12
                    c.isYyuv422 = false
                    c.peakingCacheKey = peaking.cacheKey
                    c.cropCacheKey = cropKey
                    c.lastUsedSeq = ++directRamAccessSeq
                    captureDirectRamSpots(c, directY, width, stride, height)
                    captureDirectRamUvSpots(c, directUv, width, stride, uvHeight)
                    c.spotsCaptured = true
                }
                activeStageProbe.setIspBackend(PipelineStage.BACKEND_CPU_SIMD)
                directRamFramesWritten++
                return true
            }
        }
        val slot = selectSlotForFill(width, height, stride, true, isNv12, false, cropKey)
        val yBytes = slot.yuvBytes?.takeIf { it.size >= yByteCount }
            ?: ByteArray(yByteCount).also { slot.yuvBytes = it }
        val uvBytes = slot.uvBytes?.takeIf { it.size >= uvByteCount }
            ?: ByteArray(uvByteCount).also { slot.uvBytes = it }

        val semiNativeStatus = tryNativeIspPipeline(
            raw = activeRaw,
            srcW = srcW,
            srcH = srcH,
            is16Bit = is16Bit,
            yOrUyvyDst = yBytes,
            uvDst = uvBytes,
            dstW = width,
            dstH = height,
            stride = stride,
            isSemiPlanar = true,
            isNv12 = isNv12,
            exposure = exposure,
            statsEngine = statsConfig?.engine,
            colorPipeline = colorPipeline,
            peaking = peaking,
            cropRect = cropRect,
        )
        if (semiNativeStatus == NATIVE_ISP_NONE) {
            activeStageProbe.setIspBackend(PipelineStage.BACKEND_CPU_KOTLIN)
            demosaicBayerToSemiPlanarYuv(
                raw = activeRaw,
                srcW = srcW,
                srcH = srcH,
                is16Bit = is16Bit,
                yDst = yBytes,
                uvDst = uvBytes,
                dstW = width,
                dstH = height,
                stride = stride,
                nv12 = isNv12,
                exposure = exposure,
                statsEngine = statsConfig?.engine,
                colorPipeline = colorPipeline,
                cropRect = cropRect,
            )
            if (peaking.enabled) {
                MfAssistPeakingFilter.applySemiPlanar(yBytes, uvBytes, width, height, stride, isNv12, peaking)
            }
        } else {
            activeStageProbe.setIspBackend(PipelineStage.BACKEND_CPU_SIMD)
        }
        slot.rawGeneration = rawGeneration
        slot.gainSignature = gainSig
        slot.srcW = srcW
        slot.srcH = srcH
        slot.is16Bit = is16Bit
        slot.dstW = width
        slot.dstH = height
        slot.stride = stride
        slot.isSemiPlanar = true
        slot.isNv12 = isNv12
        slot.isYyuv422 = false
        slot.peakingCacheKey = peaking.cacheKey
        slot.cropCacheKey = cropKey
        slot.fusedStateKey = -1L
        slot.contentVersion = ++nextSlotContentVersion
        slot.lastUsedSeq = ++slotAccessSeq

        writeStrided2D(memory, yAddr, yBytes, width, stride, height, slot.contentVersion)
        writeStrided2D(memory, uvAddr, uvBytes, width, stride, uvHeight, slot.contentVersion)
        return true
    }

    private fun tryNativeIspPipeline(
        raw: ByteArray,
        srcW: Int,
        srcH: Int,
        is16Bit: Boolean,
        yOrUyvyDst: ByteArray,
        uvDst: ByteArray?,
        dstW: Int,
        dstH: Int,
        stride: Int,
        isSemiPlanar: Boolean,
        isNv12: Boolean,
        exposure: ExposureParams,
        statsEngine: IspStatsSramEngine?,
        colorPipeline: IspColorPipeline?,
        peaking: MfAssistPeakingFilter.PeakingConfig,
        cropRect: ResolvedCropRect = resolveCropRect(srcW, srcH, dstW, dstH, CropZoom.FULL_FRAME),
        yyuv422: Boolean = false,
    ): Int = tryNativeIspPipelineDirect(
        raw = raw,
        srcW = srcW,
        srcH = srcH,
        is16Bit = is16Bit,
        yOrUyvyDst = MemorySegment.ofArray(yOrUyvyDst),
        uvDst = if (uvDst != null) MemorySegment.ofArray(uvDst) else MemorySegment.NULL,
        dstW = dstW,
        dstH = dstH,
        stride = stride,
        isSemiPlanar = isSemiPlanar,
        isNv12 = isNv12,
        exposure = exposure,
        statsEngine = statsEngine,
        colorPipeline = colorPipeline,
        peaking = peaking,
        cropRect = cropRect,
        yyuv422 = yyuv422,
    )

    private fun tryNativeIspPipelineDirect(
        raw: ByteArray,
        srcW: Int,
        srcH: Int,
        is16Bit: Boolean,
        yOrUyvyDst: MemorySegment,
        uvDst: MemorySegment,
        dstW: Int,
        dstH: Int,
        stride: Int,
        isSemiPlanar: Boolean,
        isNv12: Boolean,
        exposure: ExposureParams,
        statsEngine: IspStatsSramEngine?,
        colorPipeline: IspColorPipeline?,
        peaking: MfAssistPeakingFilter.PeakingConfig,
        cropRect: ResolvedCropRect = resolveCropRect(srcW, srcH, dstW, dstH, CropZoom.FULL_FRAME),
        yyuv422: Boolean = false,
    ): Int {
        if (!allowNativeSimd || !NativeIspSimdBridge.isAvailable || colorPipeline?.hasObPivot == true) return NATIVE_ISP_NONE
        val sameDims = !cropRect.zoomed && cropRect.offX == 0 && cropRect.offY == 0 && srcW == dstW && srcH == dstH
        val fitW = cropRect.fitW
        val fitH = cropRect.fitH
        val offX = cropRect.offX
        val offY = cropRect.offY
        val endX = offX + fitW
        val srcXMap = ensureSrcXMap(dstW, srcW, cropRect.cropX, cropRect.cropW, fitW, offX, endX, sameDims)
        val effectiveRaw: ByteArray
        val effectiveSrcH: Int
        if (cropRect.zoomed && (cropRect.cropY > 0 || cropRect.cropH < srcH)) {
            // cropY is even-aligned by resolveCropRect, preserving RGGB Bayer phase at row 0 of the slice.
            val rowBytes = srcW * (if (is16Bit) 2 else 1)
            val sliceBytes = cropRect.cropH * rowBytes
            val slice = croppedRawScratch?.takeIf { it.size >= sliceBytes }
                ?: ByteArray(sliceBytes).also { croppedRawScratch = it }
            System.arraycopy(raw, cropRect.cropY * rowBytes, slice, 0, sliceBytes)
            effectiveRaw = slice
            effectiveSrcH = cropRect.cropH
        } else {
            effectiveRaw = raw
            effectiveSrcH = srcH
        }
        val hasCcm = colorPipeline?.hasCcm == true
        val hasYuvMat = colorPipeline?.hasYuvMatrix == true
        val monoMode = colorPipeline?.monochromeMode == true
        val lutR = if (colorPipeline?.hasToneLut == true) colorPipeline.toneLutR else LINEAR_TO_SRGB
        val lutG = if (colorPipeline?.hasToneLut == true) colorPipeline.toneLutG else LINEAR_TO_SRGB
        val lutB = if (colorPipeline?.hasToneLut == true) colorPipeline.toneLutB else LINEAR_TO_SRGB

        var flags = 0
        if (hasCcm) flags = flags or NativeIspSimdBridge.FLAG_HAS_CCM
        if (hasYuvMat) flags = flags or NativeIspSimdBridge.FLAG_HAS_YUV_MAT
        if (monoMode) flags = flags or NativeIspSimdBridge.FLAG_MONO_MODE
        if (peaking.enabled) flags = flags or NativeIspSimdBridge.FLAG_PEAKING
        if (!isSemiPlanar && yyuv422) flags = flags or NativeIspSimdBridge.FLAG_YYUV422
        val effectiveBl12 = if (is16Bit) exposure.blackLevel12.coerceIn(0, 4094) else 0
        if (effectiveBl12 > 0) {
            flags = flags or ((effectiveBl12 and 0xFFF) shl NativeIspSimdBridge.FLAG_BLACK_LEVEL_SHIFT)
        }

        val cfg = ispCfgScratch
        cfg[0] = srcW
        cfg[1] = effectiveSrcH
        cfg[2] = if (is16Bit) 1 else 0
        cfg[3] = dstW
        cfg[4] = dstH
        cfg[5] = stride
        cfg[6] = if (isSemiPlanar) 1 else 0
        cfg[7] = if (isNv12) 1 else 0
        cfg[8] = offX
        cfg[9] = offY
        cfg[10] = fitW
        cfg[11] = fitH
        cfg[12] = exposure.gainR1024
        cfg[13] = exposure.gainG1024
        cfg[14] = exposure.gainB1024
        cfg[15] = flags
        cfg[16] = colorPipeline?.yuvShift ?: 10
        cfg[17] = peaking.effectiveThreshold
        cfg[18] = (peaking.highlightY and 0xFF) or ((peaking.cb and 0xFF) shl 8) or ((peaking.cr and 0xFF) shl 16)
        cfg[19] = 0

        val histBuf = if (statsEngine != null) histYrgbScratch else null
        val stamped = NativeIspSimdBridge.demosaicYuvMtDirect(
            raw = effectiveRaw,
            yOrUyvyDst = yOrUyvyDst,
            uvDst = uvDst,
            srcXMap = srcXMap,
            ccm = if (hasCcm) colorPipeline.ccm else null,
            lutR = lutR,
            lutG = lutG,
            lutB = lutB,
            lut3d16 = null,
            yuvMat = if (hasYuvMat) colorPipeline.yuv else null,
            histYrgb = histBuf,
            outAfContrast = null,
            cfg = cfg,
        )
        if (stamped < 0) return NATIVE_ISP_NONE
        if (statsEngine != null && histBuf != null) {
            statsEngine.commitHistogramFromInterleaved(histBuf)
        }
        return NATIVE_ISP_DONE_COMPLETE
    }

    private fun demosaicBayerToSemiPlanarYuv(
        raw: ByteArray,
        srcW: Int,
        srcH: Int,
        is16Bit: Boolean,
        yDst: ByteArray,
        uvDst: ByteArray,
        dstW: Int,
        dstH: Int,
        stride: Int,
        nv12: Boolean,
        exposure: ExposureParams = DEFAULT_EXPOSURE_PARAMS,
        statsEngine: IspStatsSramEngine? = null,
        colorPipeline: IspColorPipeline? = null,
        cropRect: ResolvedCropRect = resolveCropRect(srcW, srcH, dstW, dstH, CropZoom.FULL_FRAME),
    ) {
        statsEngine?.beginHistogram()
        val gainR = exposure.gainR1024
        val gainG = exposure.gainG1024
        val gainB = exposure.gainB1024
        val unityGain = exposure.isUnityGain
        val hasCcm = colorPipeline?.hasCcm == true
        val ccm = colorPipeline?.ccm
        val preLutR = if (colorPipeline?.hasObPivot == true) colorPipeline.preCcmLutR else null
        val preLutG = if (colorPipeline?.hasObPivot == true) colorPipeline.preCcmLutG else null
        val preLutB = if (colorPipeline?.hasObPivot == true) colorPipeline.preCcmLutB else null
        val bl12 = if (is16Bit && preLutR == null) exposure.blackLevel12.coerceIn(0, 4094) else 0
        val blackScaleQ16 = computeBlackScaleQ16(bl12)
        val lutR = if (colorPipeline?.hasToneLut == true) colorPipeline.toneLutR else LINEAR_TO_SRGB
        val lutG = if (colorPipeline?.hasToneLut == true) colorPipeline.toneLutG else LINEAR_TO_SRGB
        val lutB = if (colorPipeline?.hasToneLut == true) colorPipeline.toneLutB else LINEAR_TO_SRGB
        val monoMode = colorPipeline?.monochromeMode == true
        val yuvMat = colorPipeline?.takeIf { it.hasYuvMatrix }?.yuv
        val yuvShift = colorPipeline?.yuvShift ?: 10
        val yuvHalf = 1 shl (yuvShift - 1)
        val sameDims = !cropRect.zoomed && cropRect.offX == 0 && cropRect.offY == 0 && srcW == dstW && srcH == dstH
        val fitW = cropRect.fitW
        val fitH = cropRect.fitH
        val offX = cropRect.offX
        val offY = cropRect.offY
        val endX = offX + fitW
        val endY = offY + fitH
        val maxX = srcW - 1
        val maxY = srcH - 1
        val srcXMap = ensureSrcXMap(dstW, srcW, cropRect.cropX, cropRect.cropW, fitW, offX, endX, sameDims)
        val uvMaxRow = (if (nv12) dstH / 2 else dstH) - 1

        for (y in 0 until dstH) {
            val yRowOff = y * stride
            val writeUvRow = !nv12 || (y and 1) == 0
            val uvRowIdx = if (nv12) y ushr 1 else y
            val uvRowOff = uvRowIdx * stride
            if (y < offY || y >= endY) {
                Arrays.fill(yDst, yRowOff, yRowOff + dstW, 0.toByte())
                if (writeUvRow) {
                    Arrays.fill(uvDst, uvRowOff, uvRowOff + dstW, 0x80.toByte())
                }
            } else {
                val sy = if (sameDims) y else (cropRect.cropY + (((y - offY).toLong() * cropRect.cropH) / fitH).toInt()).coerceIn(0, maxY)
                // Mirror edge rows by 1 to preserve 2x2 RGGB Bayer CFA parity on top/bottom borders (BUG-V3-7-6).
                val yPrev = if (sy > 0) sy - 1 else minOf(1, maxY)
                val yNext = if (sy < maxY) sy + 1 else maxOf(0, maxY - 1)
                val rowCurr = sy * srcW
                val rowPrev = yPrev * srcW
                val rowNext = yNext * srcW
                val syOdd = (sy and 1) != 0
                var x = 0
                while (x < dstW) {
                    val inX0 = x >= offX && x < endX
                    val x1 = x + 1
                    val inX1 = x1 >= offX && x1 < endX
                    if (!inX0 && !inX1) {
                        yDst[yRowOff + x] = 0
                        yDst[yRowOff + x1] = 0
                        if (writeUvRow) {
                            uvDst[uvRowOff + x] = 0x80.toByte()
                            uvDst[uvRowOff + x1] = 0x80.toByte()
                        }
                    } else {
                        var r0 = 0
                        var g0 = 0
                        var b0 = 0
                        var y0 = 0
                        if (inX0) {
                            val sx0 = srcXMap[x]
                            val packed0 = if (is16Bit) {
                                demosaicPixelSrgb16(raw, maxX, sx0, rowCurr, rowPrev, rowNext, syOdd, gainR, gainG, gainB, unityGain, hasCcm, ccm, lutR, lutG, lutB, preLutR, preLutG, preLutB, bl12, blackScaleQ16)
                            } else {
                                demosaicPixelSrgb8(raw, maxX, sx0, rowCurr, rowPrev, rowNext, syOdd, gainR, gainG, gainB, unityGain, hasCcm, ccm, lutR, lutG, lutB, preLutR, preLutG, preLutB)
                            }
                            r0 = packed0 and 0xFF
                            g0 = (packed0 ushr 8) and 0xFF
                            b0 = (packed0 ushr 16) and 0xFF
                            y0 = if (yuvMat != null) {
                                ((yuvMat[0] * r0 + yuvMat[1] * g0 + yuvMat[2] * b0 + yuvHalf) shr yuvShift).coerceIn(0, 255)
                            } else {
                                ((77 * r0 + 150 * g0 + 29 * b0 + 128) shr 8).coerceIn(0, 255)
                            }
                            statsEngine?.addHistogramPixel(y0, r0, g0, b0)
                        }
                        var r1 = 0
                        var g1 = 0
                        var b1 = 0
                        var y1 = 0
                        if (inX1) {
                            val sx1 = srcXMap[x1]
                            val packed1 = if (is16Bit) {
                                demosaicPixelSrgb16(raw, maxX, sx1, rowCurr, rowPrev, rowNext, syOdd, gainR, gainG, gainB, unityGain, hasCcm, ccm, lutR, lutG, lutB, preLutR, preLutG, preLutB, bl12, blackScaleQ16)
                            } else {
                                demosaicPixelSrgb8(raw, maxX, sx1, rowCurr, rowPrev, rowNext, syOdd, gainR, gainG, gainB, unityGain, hasCcm, ccm, lutR, lutG, lutB, preLutR, preLutG, preLutB)
                            }
                            r1 = packed1 and 0xFF
                            g1 = (packed1 ushr 8) and 0xFF
                            b1 = (packed1 ushr 16) and 0xFF
                            y1 = if (yuvMat != null) {
                                ((yuvMat[0] * r1 + yuvMat[1] * g1 + yuvMat[2] * b1 + yuvHalf) shr yuvShift).coerceIn(0, 255)
                            } else {
                                ((77 * r1 + 150 * g1 + 29 * b1 + 128) shr 8).coerceIn(0, 255)
                            }
                            statsEngine?.addHistogramPixel(y1, r1, g1, b1)
                        }
                        yDst[yRowOff + x] = y0.toByte()
                        yDst[yRowOff + x1] = y1.toByte()
                        if (writeUvRow) {
                            val avgR: Int
                            val avgG: Int
                            val avgB: Int
                            if (inX0 && inX1) {
                                avgR = (r0 + r1) ushr 1
                                avgG = (g0 + g1) ushr 1
                                avgB = (b0 + b1) ushr 1
                            } else if (inX0) {
                                avgR = r0
                                avgG = g0
                                avgB = b0
                            } else {
                                avgR = r1
                                avgG = g1
                                avgB = b1
                            }
                            val u: Int
                            val v: Int
                            if (monoMode) {
                                u = 128
                                v = 128
                            } else if (yuvMat != null) {
                                u = (((yuvMat[3] * avgR + yuvMat[4] * avgG + yuvMat[5] * avgB + yuvHalf) shr yuvShift) + 128).coerceIn(0, 255)
                                v = (((yuvMat[6] * avgR + yuvMat[7] * avgG + yuvMat[8] * avgB + yuvHalf) shr yuvShift) + 128).coerceIn(0, 255)
                            } else {
                                u = (((-43 * avgR - 85 * avgG + 128 * avgB + 128) shr 8) + 128).coerceIn(0, 255)
                                v = (((128 * avgR - 107 * avgG - 21 * avgB + 128) shr 8) + 128).coerceIn(0, 255)
                            }
                            uvDst[uvRowOff + x] = u.toByte()
                            uvDst[uvRowOff + x1] = v.toByte()
                        }
                    }
                    x += 2
                }
            }
            if (y < dstH - 1 && stride > dstW) {
                Arrays.fill(yDst, yRowOff + dstW, yRowOff + stride, 0.toByte())
            }
            if (writeUvRow && uvRowIdx < uvMaxRow && stride > dstW) {
                Arrays.fill(uvDst, uvRowOff + dstW, uvRowOff + stride, 0.toByte())
            }
        }
        statsEngine?.commitHistogram()
    }

    private fun demosaicBayerToUyvy(
        raw: ByteArray,
        srcW: Int,
        srcH: Int,
        is16Bit: Boolean,
        dst: ByteArray,
        dstW: Int,
        dstH: Int,
        stride: Int,
        exposure: ExposureParams = DEFAULT_EXPOSURE_PARAMS,
        statsEngine: IspStatsSramEngine? = null,
        colorPipeline: IspColorPipeline? = null,
        cropRect: ResolvedCropRect = resolveCropRect(srcW, srcH, dstW, dstH, CropZoom.FULL_FRAME),
    ) {
        statsEngine?.beginHistogram()
        val gainR = exposure.gainR1024
        val gainG = exposure.gainG1024
        val gainB = exposure.gainB1024
        val unityGain = exposure.isUnityGain
        val hasCcm = colorPipeline?.hasCcm == true
        val ccm = colorPipeline?.ccm
        val preLutR = if (colorPipeline?.hasObPivot == true) colorPipeline.preCcmLutR else null
        val preLutG = if (colorPipeline?.hasObPivot == true) colorPipeline.preCcmLutG else null
        val preLutB = if (colorPipeline?.hasObPivot == true) colorPipeline.preCcmLutB else null
        val bl12 = if (is16Bit && preLutR == null) exposure.blackLevel12.coerceIn(0, 4094) else 0
        val blackScaleQ16 = computeBlackScaleQ16(bl12)
        val lutR = if (colorPipeline?.hasToneLut == true) colorPipeline.toneLutR else LINEAR_TO_SRGB
        val lutG = if (colorPipeline?.hasToneLut == true) colorPipeline.toneLutG else LINEAR_TO_SRGB
        val lutB = if (colorPipeline?.hasToneLut == true) colorPipeline.toneLutB else LINEAR_TO_SRGB
        val monoMode = colorPipeline?.monochromeMode == true
        val yuvMat = colorPipeline?.takeIf { it.hasYuvMatrix }?.yuv
        val yuvShift = colorPipeline?.yuvShift ?: 10
        val yuvHalf = 1 shl (yuvShift - 1)
        val sameDims = !cropRect.zoomed && cropRect.offX == 0 && cropRect.offY == 0 && srcW == dstW && srcH == dstH
        val fitW = cropRect.fitW
        val fitH = cropRect.fitH
        val offX = cropRect.offX
        val offY = cropRect.offY
        val endX = offX + fitW
        val endY = offY + fitH
        val maxX = srcW - 1
        val maxY = srcH - 1
        val srcXMap = ensureSrcXMap(dstW, srcW, cropRect.cropX, cropRect.cropW, fitW, offX, endX, sameDims)

        for (y in 0 until dstH) {
            val rowOff = y * stride
            if (y < offY || y >= endY) {
                var outIdx = rowOff
                val rowEnd = rowOff + dstW * 2
                while (outIdx < rowEnd) {
                    dst[outIdx] = 0x80.toByte()
                    dst[outIdx + 1] = 0
                    dst[outIdx + 2] = 0x80.toByte()
                    dst[outIdx + 3] = 0
                    outIdx += 4
                }
            } else {
                val sy = if (sameDims) y else (cropRect.cropY + (((y - offY).toLong() * cropRect.cropH) / fitH).toInt()).coerceIn(0, maxY)
                // Mirror edge rows by 1 to preserve 2x2 RGGB Bayer CFA parity on top/bottom borders (BUG-V3-7-6).
                val yPrev = if (sy > 0) sy - 1 else minOf(1, maxY)
                val yNext = if (sy < maxY) sy + 1 else maxOf(0, maxY - 1)
                val rowCurr = sy * srcW
                val rowPrev = yPrev * srcW
                val rowNext = yNext * srcW
                val syOdd = (sy and 1) != 0
                var x = 0
                var outIdx = rowOff
                while (x < dstW) {
                    val inX0 = x >= offX && x < endX
                    val x1 = x + 1
                    val inX1 = x1 >= offX && x1 < endX
                    if (!inX0 && !inX1) {
                        dst[outIdx] = 0x80.toByte()
                        dst[outIdx + 1] = 0
                        dst[outIdx + 2] = 0x80.toByte()
                        dst[outIdx + 3] = 0
                    } else {
                        var r0 = 0
                        var g0 = 0
                        var b0 = 0
                        var y0 = 0
                        if (inX0) {
                            val sx0 = srcXMap[x]
                            val packed0 = if (is16Bit) {
                                demosaicPixelSrgb16(raw, maxX, sx0, rowCurr, rowPrev, rowNext, syOdd, gainR, gainG, gainB, unityGain, hasCcm, ccm, lutR, lutG, lutB, preLutR, preLutG, preLutB, bl12, blackScaleQ16)
                            } else {
                                demosaicPixelSrgb8(raw, maxX, sx0, rowCurr, rowPrev, rowNext, syOdd, gainR, gainG, gainB, unityGain, hasCcm, ccm, lutR, lutG, lutB, preLutR, preLutG, preLutB)
                            }
                            r0 = packed0 and 0xFF
                            g0 = (packed0 ushr 8) and 0xFF
                            b0 = (packed0 ushr 16) and 0xFF
                            y0 = if (yuvMat != null) {
                                ((yuvMat[0] * r0 + yuvMat[1] * g0 + yuvMat[2] * b0 + yuvHalf) shr yuvShift).coerceIn(0, 255)
                            } else {
                                ((77 * r0 + 150 * g0 + 29 * b0 + 128) shr 8).coerceIn(0, 255)
                            }
                            statsEngine?.addHistogramPixel(y0, r0, g0, b0)
                        }
                        var r1 = 0
                        var g1 = 0
                        var b1 = 0
                        var y1 = 0
                        if (inX1) {
                            val sx1 = srcXMap[x1]
                            val packed1 = if (is16Bit) {
                                demosaicPixelSrgb16(raw, maxX, sx1, rowCurr, rowPrev, rowNext, syOdd, gainR, gainG, gainB, unityGain, hasCcm, ccm, lutR, lutG, lutB, preLutR, preLutG, preLutB, bl12, blackScaleQ16)
                            } else {
                                demosaicPixelSrgb8(raw, maxX, sx1, rowCurr, rowPrev, rowNext, syOdd, gainR, gainG, gainB, unityGain, hasCcm, ccm, lutR, lutG, lutB, preLutR, preLutG, preLutB)
                            }
                            r1 = packed1 and 0xFF
                            g1 = (packed1 ushr 8) and 0xFF
                            b1 = (packed1 ushr 16) and 0xFF
                            y1 = if (yuvMat != null) {
                                ((yuvMat[0] * r1 + yuvMat[1] * g1 + yuvMat[2] * b1 + yuvHalf) shr yuvShift).coerceIn(0, 255)
                            } else {
                                ((77 * r1 + 150 * g1 + 29 * b1 + 128) shr 8).coerceIn(0, 255)
                            }
                            statsEngine?.addHistogramPixel(y1, r1, g1, b1)
                        }
                        val avgR: Int
                        val avgG: Int
                        val avgB: Int
                        if (inX0 && inX1) {
                            avgR = (r0 + r1) ushr 1
                            avgG = (g0 + g1) ushr 1
                            avgB = (b0 + b1) ushr 1
                        } else if (inX0) {
                            avgR = r0
                            avgG = g0
                            avgB = b0
                        } else {
                            avgR = r1
                            avgG = g1
                            avgB = b1
                        }
                        val u: Int
                        val v: Int
                        if (monoMode) {
                            u = 128
                            v = 128
                        } else if (yuvMat != null) {
                            u = (((yuvMat[3] * avgR + yuvMat[4] * avgG + yuvMat[5] * avgB + yuvHalf) shr yuvShift) + 128).coerceIn(0, 255)
                            v = (((yuvMat[6] * avgR + yuvMat[7] * avgG + yuvMat[8] * avgB + yuvHalf) shr yuvShift) + 128).coerceIn(0, 255)
                        } else {
                            u = (((-43 * avgR - 85 * avgG + 128 * avgB + 128) shr 8) + 128).coerceIn(0, 255)
                            v = (((128 * avgR - 107 * avgG - 21 * avgB + 128) shr 8) + 128).coerceIn(0, 255)
                        }
                        dst[outIdx] = u.toByte()
                        dst[outIdx + 1] = y0.toByte()
                        dst[outIdx + 2] = v.toByte()
                        dst[outIdx + 3] = y1.toByte()
                    }
                    x += 2
                    outIdx += 4
                }
            }
            if (y < dstH - 1 && stride > dstW * 2) {
                Arrays.fill(dst, rowOff + dstW * 2, rowOff + stride, 0.toByte())
            }
        }
        statsEngine?.commitHistogram()
    }

    /**
     * Converts a LiveView frame residing in guest RAM (packed YYUV422 or semi-planar NV12) into
     * host `0xFFRRGGBB` XRGB8888 scanout pixels via our hand-written x86-64 AVX2 ASM kernels
     * (`fuji_isp_yyuv422_to_xrgb8888_mt` / `fuji_isp_nv12_to_xrgb8888_mt`), with zero-copy
     * `DirectGuestRamPort` fast path and bit-exact pure-Kotlin Q6 scalar fallback.
     */
    fun convertGuestLiveViewToXrgb8888(
        memory: DmaMemory,
        plane0Addr: Long,
        plane1Addr: Long,
        stride: Int,
        width: Int,
        height: Int,
        isNv12: Boolean,
        dstXrgb: IntArray,
        dstStridePx: Int = width,
        bt709: Boolean = false,
        threads: Int = 0,
    ): Boolean {
        if (width < 2 || height < 2 || stride < width || dstStridePx < width) return false
        if (dstXrgb.size < (height - 1) * dstStridePx + width) return false
        val direct = memory as? DirectGuestRamPort
        return if (isNv12) {
            val uvAddr = if (plane1Addr != 0L) plane1Addr else plane0Addr + height.toLong() * stride
            val uvH = (height + 1) ushr 1
            val ySpan = (height - 1L) * stride + width
            val uvSpan = (uvH - 1L) * stride + ((width + 1) and 1.inv())
            if (direct != null && isAvx2ScanoutAvailable) {
                val ySeg = direct.sliceDirect(plane0Addr, ySpan, write = false)
                val uvSeg = direct.sliceDirect(uvAddr, uvSpan, write = false)
                if (ySeg != null && uvSeg != null &&
                    convertNv12ToXrgb8888Direct(
                        ySeg, uvSeg, stride, stride, MemorySegment.ofArray(dstXrgb), dstStridePx,
                        width, height, bt709, threads,
                    )
                ) {
                    return true
                }
            }
            val yBuf = ByteArray(ySpan.toInt())
            val uvBuf = ByteArray(uvSpan.toInt())
            memory.read(plane0Addr, ByteBuffer.wrap(yBuf))
            memory.read(uvAddr, ByteBuffer.wrap(uvBuf))
            convertNv12ToXrgb8888(yBuf, uvBuf, stride, stride, dstXrgb, dstStridePx, width, height, bt709, threads)
        } else {
            if (stride < width * 2) return false
            val span = (height - 1L) * stride + width.toLong() * 2L
            if (direct != null && isAvx2ScanoutAvailable) {
                val srcSeg = direct.sliceDirect(plane0Addr, span, write = false)
                if (srcSeg != null &&
                    convertYyuv422ToXrgb8888Direct(
                        srcSeg, stride, MemorySegment.ofArray(dstXrgb), dstStridePx,
                        width, height, bt709, threads,
                    )
                ) {
                    return true
                }
            }
            val srcBuf = ByteArray(span.toInt())
            memory.read(plane0Addr, ByteBuffer.wrap(srcBuf))
            convertYyuv422ToXrgb8888(srcBuf, stride, dstXrgb, dstStridePx, width, height, bt709, threads)
        }
    }

    companion object {
        private object Avx2ScanoutNative {
            private val arena = Arena.global()
            private val lock = Any()
            @Volatile private var attempted = false
            @Volatile private var yyuvToXrgbHandle: MethodHandle? = null
            @Volatile private var nv12ToXrgbHandle: MethodHandle? = null

            val isAvailable: Boolean
                get() {
                    if (NativeIspSimdBridge.forceDisabled) return false
                    ensureLoaded()
                    return yyuvToXrgbHandle != null && nv12ToXrgbHandle != null
                }

            private fun ensureLoaded() {
                if (attempted) return
                synchronized(lock) {
                    if (attempted) return
                    attempted = true
                    if (!NativeIspSimdBridge.ensureLoaded()) return
                    val libPathStr = NativeIspSimdBridge.loadedLibraryPath ?: return
                    try {
                        val lib = SymbolLookup.libraryLookup(Path.of(libPathStr), arena)
                        val linker = Linker.nativeLinker()
                        val critical = Linker.Option.critical(true)
                        yyuvToXrgbHandle = lib.find("fuji_isp_yyuv422_to_xrgb8888_mt").orElse(null)?.let { sym ->
                            linker.downcallHandle(
                                sym,
                                FunctionDescriptor.of(
                                    ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS,  // src_yyuv
                                    ValueLayout.JAVA_INT, // src_stride
                                    ValueLayout.ADDRESS,  // dst_xrgb
                                    ValueLayout.JAVA_INT, // dst_stride_px
                                    ValueLayout.JAVA_INT, // width
                                    ValueLayout.JAVA_INT, // height
                                    ValueLayout.JAVA_INT, // bt709
                                    ValueLayout.JAVA_INT, // threads
                                ),
                                critical,
                            )
                        }
                        nv12ToXrgbHandle = lib.find("fuji_isp_nv12_to_xrgb8888_mt").orElse(null)?.let { sym ->
                            linker.downcallHandle(
                                sym,
                                FunctionDescriptor.of(
                                    ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS,  // src_y
                                    ValueLayout.ADDRESS,  // src_uv
                                    ValueLayout.JAVA_INT, // src_y_stride
                                    ValueLayout.JAVA_INT, // src_uv_stride
                                    ValueLayout.ADDRESS,  // dst_xrgb
                                    ValueLayout.JAVA_INT, // dst_stride_px
                                    ValueLayout.JAVA_INT, // width
                                    ValueLayout.JAVA_INT, // height
                                    ValueLayout.JAVA_INT, // bt709
                                    ValueLayout.JAVA_INT, // threads
                                ),
                                critical,
                            )
                        }
                    } catch (_: Throwable) {
                        yyuvToXrgbHandle = null
                        nv12ToXrgbHandle = null
                    }
                }
            }

            fun yyuv422ToXrgbDirect(
                srcYyuv: MemorySegment, srcStride: Int,
                dstXrgb: MemorySegment, dstStridePx: Int,
                width: Int, height: Int, bt709: Boolean, threads: Int,
            ): Boolean {
                if (NativeIspSimdBridge.forceDisabled) return false
                ensureLoaded()
                val h = yyuvToXrgbHandle ?: return false
                return try {
                    (h.invokeExact(
                        srcYyuv, srcStride, dstXrgb, dstStridePx,
                        width, height, if (bt709) 1 else 0, threads,
                    ) as Int) == 0
                } catch (_: Throwable) {
                    false
                }
            }

            fun nv12ToXrgbDirect(
                srcY: MemorySegment, srcUv: MemorySegment,
                srcYStride: Int, srcUvStride: Int,
                dstXrgb: MemorySegment, dstStridePx: Int,
                width: Int, height: Int, bt709: Boolean, threads: Int,
            ): Boolean {
                if (NativeIspSimdBridge.forceDisabled) return false
                ensureLoaded()
                val h = nv12ToXrgbHandle ?: return false
                return try {
                    (h.invokeExact(
                        srcY, srcUv, srcYStride, srcUvStride,
                        dstXrgb, dstStridePx, width, height, if (bt709) 1 else 0, threads,
                    ) as Int) == 0
                } catch (_: Throwable) {
                    false
                }
            }
        }

        val isAvx2ScanoutAvailable: Boolean
            get() = Avx2ScanoutNative.isAvailable

        fun convertYyuv422ToXrgb8888Direct(
            srcYyuv: MemorySegment,
            srcStride: Int,
            dstXrgb: MemorySegment,
            dstStridePx: Int,
            width: Int,
            height: Int,
            bt709: Boolean = false,
            threads: Int = 0,
        ): Boolean = Avx2ScanoutNative.yyuv422ToXrgbDirect(
            srcYyuv, srcStride, dstXrgb, dstStridePx, width, height, bt709, threads,
        )

        fun convertNv12ToXrgb8888Direct(
            srcY: MemorySegment,
            srcUv: MemorySegment,
            srcYStride: Int,
            srcUvStride: Int,
            dstXrgb: MemorySegment,
            dstStridePx: Int,
            width: Int,
            height: Int,
            bt709: Boolean = false,
            threads: Int = 0,
        ): Boolean = Avx2ScanoutNative.nv12ToXrgbDirect(
            srcY, srcUv, srcYStride, srcUvStride, dstXrgb, dstStridePx, width, height, bt709, threads,
        )

        fun convertYyuv422ToXrgb8888(
            srcYyuv: ByteArray,
            srcStride: Int,
            dstXrgb: IntArray,
            dstStridePx: Int,
            width: Int,
            height: Int,
            bt709: Boolean = false,
            threads: Int = 0,
        ): Boolean {
            if (width < 2 || height < 1 || srcStride < width * 2 || dstStridePx < width) return false
            if (Avx2ScanoutNative.yyuv422ToXrgbDirect(
                    MemorySegment.ofArray(srcYyuv), srcStride,
                    MemorySegment.ofArray(dstXrgb), dstStridePx,
                    width, height, bt709, threads,
                )
            ) {
                return true
            }
            // Bit-exact pure-Kotlin Q6 integer scalar fallback
            val cRv = if (bt709) 101 else 90
            val cGu = if (bt709) -12 else -22
            val cGv = if (bt709) -30 else -46
            val cBu = if (bt709) 119 else 113
            val pairs = width ushr 1
            for (y in 0 until height) {
                val sRow = y * srcStride
                val dRow = y * dstStridePx
                for (p in 0 until pairs) {
                    val o = sRow + (p shl 2)
                    val y0 = ((srcYyuv[o].toInt() and 0xff) shl 6) + 32
                    val y1 = ((srcYyuv[o + 1].toInt() and 0xff) shl 6) + 32
                    val d = (srcYyuv[o + 2].toInt() and 0xff) - 128
                    val e = (srcYyuv[o + 3].toInt() and 0xff) - 128
                    val rd = e * cRv
                    val gd = d * cGu + e * cGv
                    val bd = d * cBu
                    val r0 = ((y0 + rd) shr 6).coerceIn(0, 255)
                    val g0 = ((y0 + gd) shr 6).coerceIn(0, 255)
                    val b0 = ((y0 + bd) shr 6).coerceIn(0, 255)
                    val r1 = ((y1 + rd) shr 6).coerceIn(0, 255)
                    val g1 = ((y1 + gd) shr 6).coerceIn(0, 255)
                    val b1 = ((y1 + bd) shr 6).coerceIn(0, 255)
                    dstXrgb[dRow + (p shl 1)] = (0xFF shl 24) or (r0 shl 16) or (g0 shl 8) or b0
                    dstXrgb[dRow + (p shl 1) + 1] = (0xFF shl 24) or (r1 shl 16) or (g1 shl 8) or b1
                }
            }
            return true
        }

        fun convertNv12ToXrgb8888(
            srcY: ByteArray,
            srcUv: ByteArray,
            srcYStride: Int,
            srcUvStride: Int,
            dstXrgb: IntArray,
            dstStridePx: Int,
            width: Int,
            height: Int,
            bt709: Boolean = false,
            threads: Int = 0,
        ): Boolean {
            if (width < 2 || height < 2 || srcYStride < width || srcUvStride < ((width + 1) and 1.inv()) || dstStridePx < width) {
                return false
            }
            if (Avx2ScanoutNative.nv12ToXrgbDirect(
                    MemorySegment.ofArray(srcY), MemorySegment.ofArray(srcUv),
                    srcYStride, srcUvStride,
                    MemorySegment.ofArray(dstXrgb), dstStridePx,
                    width, height, bt709, threads,
                )
            ) {
                return true
            }
            val cRv = if (bt709) 101 else 90
            val cGu = if (bt709) -12 else -22
            val cGv = if (bt709) -30 else -46
            val cBu = if (bt709) 119 else 113
            for (y in 0 until height) {
                val yRow = y * srcYStride
                val uvRow = (y ushr 1) * srcUvStride
                val dRow = y * dstStridePx
                for (x in 0 until width) {
                    val y64 = ((srcY[yRow + x].toInt() and 0xff) shl 6) + 32
                    val uvOff = uvRow + (x and 1.inv())
                    val d = (srcUv[uvOff].toInt() and 0xff) - 128
                    val e = (srcUv[uvOff + 1].toInt() and 0xff) - 128
                    val r = ((y64 + e * cRv) shr 6).coerceIn(0, 255)
                    val g = ((y64 + d * cGu + e * cGv) shr 6).coerceIn(0, 255)
                    val b = ((y64 + d * cBu) shr 6).coerceIn(0, 255)
                    dstXrgb[dRow + x] = (0xFF shl 24) or (r shl 16) or (g shl 8) or b
                }
            }
            return true
        }
        private fun computeStillCrop(sW: Int, sH: Int, width: Int, height: Int, cropFactor: Double): IntArray {
            val srcAspect = sW.toDouble() / sH.toDouble()
            val dstAspect = width.toDouble() / height.toDouble()
            val baseCropW: Double
            val baseCropH: Double
            if (srcAspect > dstAspect) {
                baseCropH = sH.toDouble()
                baseCropW = (sH.toDouble() * dstAspect).coerceAtMost(sW.toDouble())
            } else {
                baseCropW = sW.toDouble()
                baseCropH = (sW.toDouble() / dstAspect).coerceAtMost(sH.toDouble())
            }
            val effFactor = cropFactor.coerceIn(1.0, 4.0)
            val cW = ((baseCropW / effFactor).roundToInt().coerceIn(2, sW)) and 1.inv()
            val cH = ((baseCropH / effFactor).roundToInt().coerceIn(2, sH)) and 1.inv()
            val cOffX = ((sW - cW) / 2) and 1.inv()
            val cOffY = ((sH - cH) / 2) and 1.inv()
            return intArrayOf(cOffX, cOffY, cW, cH)
        }

        private const val NATIVE_ISP_NONE = 0
        private const val NATIVE_ISP_DONE_NEEDS_YYUV = 1
        private const val NATIVE_ISP_DONE_COMPLETE = 2
        const val ENABLE_BIT_28 = 0x10000000L
        const val IDLE_BIT_8 = 0x100L
        const val UNITY_GAIN_1024 = 1024
        private const val YUV_CACHE_SLOTS = 6
        private const val DIRECT_RAM_CACHE_SLOTS = 16
        private const val DEFAULT_SENSOR_WIDTH = 1024
        private const val DEFAULT_SENSOR_HEIGHT = 576
        private const val MAX_STRIDE_BYTES = 65536L
        private const val MAX_FRAME_BYTES = 64L * 1024L * 1024L
        // 102MP GFX100S RECC_S still/RAW-conversion output (11664x8764 @ stride 31680 B = 277.6 MB); allow 512 MiB.
        private const val MAX_STILL_FRAME_BYTES = 512L * 1024L * 1024L
        private const val STILL_STRIP_MAX_BYTES = 2 * 1024 * 1024
        const val NOMINAL_DURATION_NANOS = 1000L
        const val NOMINAL_ISO = 100
        val DEFAULT_EXPOSURE_PARAMS = ExposureParams()
        private val DEFAULT_LENS = LensParameters("GF63mmF2.8", 63.0, 2.8, 10.0, 0.9, 0.0)

        private val LINEAR_TO_SRGB = IntArray(4096) { idx ->
            val c = idx / 4095.0
            val srgb = if (c <= 0.0031308) c * 12.92 else 1.055 * c.pow(1.0 / 2.4) - 0.055
            (srgb * 255.0).roundToInt().coerceIn(0, 255)
        }

        private val SAMPLE8_TO_12 = IntArray(256) { v8 -> (v8 * 4095) / 255 }

        private fun sample12From16(raw: ByteArray, idx: Int): Int {
            val off = idx shl 1
            return ((raw[off].toInt() and 0xff) or ((raw[off + 1].toInt() and 0xff) shl 8)) ushr 4
        }

        private fun sample12From8(raw: ByteArray, idx: Int): Int =
            SAMPLE8_TO_12[raw[idx].toInt() and 0xff]

        private fun computeBlackScaleQ16(bl12: Int): Int {
            val clamped = bl12.coerceIn(0, 4094)
            if (clamped <= 0) return 65536
            val usable = 4095 - clamped
            return ((4095L * 65536L + (usable ushr 1)) / usable).toInt()
        }

        /**
         * Demosaics a single 16-bit Bayer pixel into packed sRGB `r | (g shl 8) | (b shl 16)`
         * with zero heap allocations and optional Q10 RGB digital gain modulation.
         */
        private fun demosaicPixelSrgb16(
            raw: ByteArray,
            maxX: Int,
            sx: Int,
            rowCurr: Int,
            rowPrev: Int,
            rowNext: Int,
            syOdd: Boolean,
            gainR1024: Int = UNITY_GAIN_1024,
            gainG1024: Int = UNITY_GAIN_1024,
            gainB1024: Int = UNITY_GAIN_1024,
            unityGain: Boolean = true,
            hasCcm: Boolean = false,
            ccm: IntArray? = null,
            lutR: IntArray = LINEAR_TO_SRGB,
            lutG: IntArray = LINEAR_TO_SRGB,
            lutB: IntArray = LINEAR_TO_SRGB,
            preLutR: IntArray? = null,
            preLutG: IntArray? = null,
            preLutB: IntArray? = null,
            blackLevel12: Int = 0,
            blackScaleQ16: Int = 65536,
        ): Int {
            // Mirror edge columns by 1 to preserve 2x2 RGGB Bayer CFA parity on left/right borders (BUG-V3-7-6).
            val xPrev = if (sx > 0) sx - 1 else minOf(1, maxX)
            val xNext = if (sx < maxX) sx + 1 else maxOf(0, maxX - 1)
            val sxOdd = (sx and 1) != 0
            val c = sample12From16(raw, rowCurr + sx)
            val rLin: Int
            val gLin: Int
            val bLin: Int
            if (!syOdd && !sxOdd) {
                rLin = c
                gLin = (sample12From16(raw, rowCurr + xPrev) +
                    sample12From16(raw, rowCurr + xNext) +
                    sample12From16(raw, rowPrev + sx) +
                    sample12From16(raw, rowNext + sx) + 2) ushr 2
                bLin = (sample12From16(raw, rowPrev + xPrev) +
                    sample12From16(raw, rowPrev + xNext) +
                    sample12From16(raw, rowNext + xPrev) +
                    sample12From16(raw, rowNext + xNext) + 2) ushr 2
            } else if (!syOdd && sxOdd) {
                rLin = (sample12From16(raw, rowCurr + xPrev) + sample12From16(raw, rowCurr + xNext) + 1) ushr 1
                gLin = c
                bLin = (sample12From16(raw, rowPrev + sx) + sample12From16(raw, rowNext + sx) + 1) ushr 1
            } else if (syOdd && !sxOdd) {
                rLin = (sample12From16(raw, rowPrev + sx) + sample12From16(raw, rowNext + sx) + 1) ushr 1
                gLin = c
                bLin = (sample12From16(raw, rowCurr + xPrev) + sample12From16(raw, rowCurr + xNext) + 1) ushr 1
            } else {
                rLin = (sample12From16(raw, rowPrev + xPrev) +
                    sample12From16(raw, rowPrev + xNext) +
                    sample12From16(raw, rowNext + xPrev) +
                    sample12From16(raw, rowNext + xNext) + 2) ushr 2
                gLin = (sample12From16(raw, rowCurr + xPrev) +
                    sample12From16(raw, rowCurr + xNext) +
                    sample12From16(raw, rowPrev + sx) +
                    sample12From16(raw, rowNext + sx) + 2) ushr 2
                bLin = c
            }
            val rNorm: Int
            val gNorm: Int
            val bNorm: Int
            if (blackLevel12 > 0 && preLutR == null) {
                rNorm = (((rLin - blackLevel12).coerceAtLeast(0) * blackScaleQ16 + 32768) ushr 16).coerceAtMost(4095)
                gNorm = (((gLin - blackLevel12).coerceAtLeast(0) * blackScaleQ16 + 32768) ushr 16).coerceAtMost(4095)
                bNorm = (((bLin - blackLevel12).coerceAtLeast(0) * blackScaleQ16 + 32768) ushr 16).coerceAtMost(4095)
            } else {
                rNorm = rLin
                gNorm = gLin
                bNorm = bLin
            }
            val rGained = if (preLutR != null) preLutR[rNorm] else if (unityGain) rNorm else ((rNorm.toLong() * gainR1024) ushr 10).toInt().coerceIn(0, 4095)
            val gGained = if (preLutG != null) preLutG[gNorm] else if (unityGain) gNorm else ((gNorm.toLong() * gainG1024) ushr 10).toInt().coerceIn(0, 4095)
            val bGained = if (preLutB != null) preLutB[bNorm] else if (unityGain) bNorm else ((bNorm.toLong() * gainB1024) ushr 10).toInt().coerceIn(0, 4095)
            val rIdx: Int
            val gIdx: Int
            val bIdx: Int
            if (hasCcm && ccm != null) {
                rIdx = ((ccm[0] * rGained + ccm[1] * gGained + ccm[2] * bGained + 512) shr 10).coerceIn(0, 4095)
                gIdx = ((ccm[3] * rGained + ccm[4] * gGained + ccm[5] * bGained + 512) shr 10).coerceIn(0, 4095)
                bIdx = ((ccm[6] * rGained + ccm[7] * gGained + ccm[8] * bGained + 512) shr 10).coerceIn(0, 4095)
            } else {
                rIdx = rGained
                gIdx = gGained
                bIdx = bGained
            }
            val r = lutR[rIdx]
            val g = lutG[gIdx]
            val b = lutB[bIdx]
            return r or (g shl 8) or (b shl 16)
        }

        /**
         * Demosaics a single 8-bit Bayer pixel into packed sRGB `r | (g shl 8) | (b shl 16)`
         * with zero heap allocations and optional Q10 RGB digital gain, CCM, and Tone LUT modulation.
         */
        private fun demosaicPixelSrgb8(
            raw: ByteArray,
            maxX: Int,
            sx: Int,
            rowCurr: Int,
            rowPrev: Int,
            rowNext: Int,
            syOdd: Boolean,
            gainR1024: Int = UNITY_GAIN_1024,
            gainG1024: Int = UNITY_GAIN_1024,
            gainB1024: Int = UNITY_GAIN_1024,
            unityGain: Boolean = true,
            hasCcm: Boolean = false,
            ccm: IntArray? = null,
            lutR: IntArray = LINEAR_TO_SRGB,
            lutG: IntArray = LINEAR_TO_SRGB,
            lutB: IntArray = LINEAR_TO_SRGB,
            preLutR: IntArray? = null,
            preLutG: IntArray? = null,
            preLutB: IntArray? = null,
        ): Int {
            // Mirror edge columns by 1 to preserve 2x2 RGGB Bayer CFA parity on left/right borders (BUG-V3-7-6).
            val xPrev = if (sx > 0) sx - 1 else minOf(1, maxX)
            val xNext = if (sx < maxX) sx + 1 else maxOf(0, maxX - 1)
            val sxOdd = (sx and 1) != 0
            val c = sample12From8(raw, rowCurr + sx)
            val rLin: Int
            val gLin: Int
            val bLin: Int
            if (!syOdd && !sxOdd) {
                rLin = c
                gLin = (sample12From8(raw, rowCurr + xPrev) +
                    sample12From8(raw, rowCurr + xNext) +
                    sample12From8(raw, rowPrev + sx) +
                    sample12From8(raw, rowNext + sx) + 2) ushr 2
                bLin = (sample12From8(raw, rowPrev + xPrev) +
                    sample12From8(raw, rowPrev + xNext) +
                    sample12From8(raw, rowNext + xPrev) +
                    sample12From8(raw, rowNext + xNext) + 2) ushr 2
            } else if (!syOdd && sxOdd) {
                rLin = (sample12From8(raw, rowCurr + xPrev) + sample12From8(raw, rowCurr + xNext) + 1) ushr 1
                gLin = c
                bLin = (sample12From8(raw, rowPrev + sx) + sample12From8(raw, rowNext + sx) + 1) ushr 1
            } else if (syOdd && !sxOdd) {
                rLin = (sample12From8(raw, rowPrev + sx) + sample12From8(raw, rowNext + sx) + 1) ushr 1
                gLin = c
                bLin = (sample12From8(raw, rowCurr + xPrev) + sample12From8(raw, rowCurr + xNext) + 1) ushr 1
            } else {
                rLin = (sample12From8(raw, rowPrev + xPrev) +
                    sample12From8(raw, rowPrev + xNext) +
                    sample12From8(raw, rowNext + xPrev) +
                    sample12From8(raw, rowNext + xNext) + 2) ushr 2
                gLin = (sample12From8(raw, rowCurr + xPrev) +
                    sample12From8(raw, rowCurr + xNext) +
                    sample12From8(raw, rowPrev + sx) +
                    sample12From8(raw, rowNext + sx) + 2) ushr 2
                bLin = c
            }
            val rGained = if (preLutR != null) preLutR[rLin] else if (unityGain) rLin else ((rLin.toLong() * gainR1024) ushr 10).toInt().coerceIn(0, 4095)
            val gGained = if (preLutG != null) preLutG[gLin] else if (unityGain) gLin else ((gLin.toLong() * gainG1024) ushr 10).toInt().coerceIn(0, 4095)
            val bGained = if (preLutB != null) preLutB[bLin] else if (unityGain) bLin else ((bLin.toLong() * gainB1024) ushr 10).toInt().coerceIn(0, 4095)
            val rIdx: Int
            val gIdx: Int
            val bIdx: Int
            if (hasCcm && ccm != null) {
                rIdx = ((ccm[0] * rGained + ccm[1] * gGained + ccm[2] * bGained + 512) shr 10).coerceIn(0, 4095)
                gIdx = ((ccm[3] * rGained + ccm[4] * gGained + ccm[5] * bGained + 512) shr 10).coerceIn(0, 4095)
                bIdx = ((ccm[6] * rGained + ccm[7] * gGained + ccm[8] * bGained + 512) shr 10).coerceIn(0, 4095)
            } else {
                rIdx = rGained
                gIdx = gGained
                bIdx = bGained
            }
            val r = lutR[rIdx]
            val g = lutG[gIdx]
            val b = lutB[bIdx]
            return r or (g shl 8) or (b shl 16)
        }
    }
}
