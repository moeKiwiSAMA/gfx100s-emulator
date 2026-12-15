package com.github.nyabanban.fuji.emulator.api.cmos

import com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import java.lang.foreign.ValueLayout
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.roundToInt

/**
 * High-performance, zero-copy, allocation-free CMOS bad-pixel injector.
 *
 * Operates exclusively on the `N` defective photosites stored in a compiled SoA [CmosDefectModel]
 * (`O(N)` full-frame or `O(K_strip)` per strip via [CmosDefectModel.rowOffsets]), touching zero
 * healthy pixels and performing zero buffer copies or per-frame heap allocations.
 */
object CmosDefectInjector {
    private const val NOMINAL_ISO = 100.0
    private val TYPE_HOT = CmosDefectType.HOT.code
    private val TYPE_DEAD = CmosDefectType.DEAD.code

    /**
     * Scales a DN sample from [srcBitDepth] to [dstBitDepth] (`8..16`), preserving full-scale
     * saturation (e.g. 14-bit `16383` -> 16-bit `65535`) and exact zero.
     */
    @JvmStatic
    fun scaleDn(dn: Int, srcBitDepth: Int, dstBitDepth: Int): Int {
        val dstMax = (1 shl dstBitDepth) - 1
        if (srcBitDepth == dstBitDepth) return dn.coerceIn(0, dstMax)
        val clamped = dn.coerceIn(0, (1 shl srcBitDepth) - 1)
        if (srcBitDepth > dstBitDepth) {
            return clamped ushr (srcBitDepth - dstBitDepth)
        }
        val shift = dstBitDepth - srcBitDepth
        val high = clamped shl shift
        val low = if (shift <= srcBitDepth) clamped ushr (srcBitDepth - shift) else 0
        return (high or low).coerceIn(0, dstMax)
    }

    /** Computes the effective thermal + ISO gain scale factor for HOT pixels. */
    @JvmStatic
    fun effectiveHotScale(model: CmosDefectModel, iso: Int): Double {
        val isoRatio = if (model.isoGainScale > 0.0 && iso > 100) {
            1.0 + model.isoGainScale * ((iso.toDouble() / NOMINAL_ISO) - 1.0)
        } else {
            1.0
        }
        return model.darkTempScale * isoRatio
    }

    private fun applySample(
        existing: Int,
        typeCode: Byte,
        rawDn: Int,
        srcBits: Int,
        dstBits: Int,
        dstMax: Int,
        hotScale: Double,
        hasHotScale: Boolean,
    ): Int {
        val scaled = scaleDn(rawDn, srcBits, dstBits)
        return when (typeCode) {
            TYPE_HOT -> {
                val target = if (hasHotScale) {
                    (scaled.toDouble() * hotScale).roundToInt().coerceIn(0, dstMax)
                } else {
                    scaled
                }
                if (target > existing) target else existing
            }
            TYPE_DEAD -> if (scaled < existing) scaled else existing
            else -> scaled // STUCK
        }
    }

    /**
     * Injects defects zero-copy in-place into a packed [ShortArray] Bayer frame.
     *
     * @return number of defective coordinates written within `[0, width) x [0, height)`.
     */
    @JvmStatic
    fun injectInPlace(
        model: CmosDefectModel,
        pixels: ShortArray,
        width: Int,
        height: Int,
        dstBitDepth: Int = model.bitDepth,
        stridePixels: Int = width,
        offsetX: Int = model.obOffsetX,
        offsetY: Int = model.obOffsetY,
        iso: Int = 100,
    ): Int {
        if (model.isEmpty || width <= 0 || height <= 0 || stridePixels < width) return 0
        require(dstBitDepth in CmosDefectConfig.MIN_BIT_DEPTH..CmosDefectConfig.MAX_BIT_DEPTH) {
            "Unsupported dstBitDepth $dstBitDepth"
        }
        val minRowY = (-offsetY).coerceAtLeast(0)
        val maxRowYExclusive = (height - offsetY).coerceAtMost(model.sensorHeight)
        if (minRowY >= maxRowYExclusive) return 0

        val startIdx = model.rowOffsets[minRowY]
        val endIdx = model.rowOffsets[maxRowYExclusive]
        if (startIdx >= endIdx) return 0

        val xs = model.xs
        val ys = model.ys
        val types = model.types
        val values = model.values
        val srcBits = model.bitDepth
        val dstMax = (1 shl dstBitDepth) - 1
        val hotScale = effectiveHotScale(model, iso)
        val hasHotScale = hotScale != 1.0

        var applied = 0
        for (i in startIdx until endIdx) {
            val dx = xs[i] + offsetX
            if (dx < 0 || dx >= width) continue
            val dy = ys[i] + offsetY
            val pixelIdx = dy * stridePixels + dx
            if (pixelIdx < 0 || pixelIdx >= pixels.size) continue
            val existing = pixels[pixelIdx].toInt() and 0xFFFF
            val updated = applySample(
                existing = existing,
                typeCode = types[i],
                rawDn = values[i].toInt() and 0xFFFF,
                srcBits = srcBits,
                dstBits = dstBitDepth,
                dstMax = dstMax,
                hotScale = hotScale,
                hasHotScale = hasHotScale,
            )
            pixels[pixelIdx] = updated.toShort()
            applied++
        }
        return applied
    }

    /**
     * Injects defects zero-copy in-place into a Bayer [ByteBuffer] (little-endian `u16` for
     * `dstBitDepth > 8`, or `u8` for `dstBitDepth == 8`) without mutating buffer position/limit.
     *
     * @return number of defective coordinates written.
     */
    @JvmStatic
    fun injectInPlace(
        model: CmosDefectModel,
        buffer: ByteBuffer,
        width: Int,
        height: Int,
        dstBitDepth: Int = model.bitDepth,
        strideBytes: Int = width * if (dstBitDepth <= 8) 1 else 2,
        offsetX: Int = model.obOffsetX,
        offsetY: Int = model.obOffsetY,
        iso: Int = 100,
    ): Int {
        if (model.isEmpty || width <= 0 || height <= 0) return 0
        require(dstBitDepth in CmosDefectConfig.MIN_BIT_DEPTH..CmosDefectConfig.MAX_BIT_DEPTH) {
            "Unsupported dstBitDepth $dstBitDepth"
        }
        val bytesPerPixel = if (dstBitDepth <= 8) 1 else 2
        if (strideBytes < width * bytesPerPixel) return 0

        val minRowY = (-offsetY).coerceAtLeast(0)
        val maxRowYExclusive = (height - offsetY).coerceAtMost(model.sensorHeight)
        if (minRowY >= maxRowYExclusive) return 0

        val startIdx = model.rowOffsets[minRowY]
        val endIdx = model.rowOffsets[maxRowYExclusive]
        if (startIdx >= endIdx) return 0

        val xs = model.xs
        val ys = model.ys
        val types = model.types
        val values = model.values
        val srcBits = model.bitDepth
        val dstMax = (1 shl dstBitDepth) - 1
        val hotScale = effectiveHotScale(model, iso)
        val hasHotScale = hotScale != 1.0
        val limit = buffer.limit()

        var applied = 0
        if (buffer.hasArray()) {
            val arr = buffer.array()
            val base = buffer.arrayOffset()
            if (bytesPerPixel == 2) {
                for (i in startIdx until endIdx) {
                    val dx = xs[i] + offsetX
                    if (dx < 0 || dx >= width) continue
                    val dy = ys[i] + offsetY
                    val relOff = dy * strideBytes + dx * 2
                    if (relOff < 0 || relOff + 1 >= limit) continue
                    val off = base + relOff
                    val existing = (arr[off].toInt() and 0xFF) or ((arr[off + 1].toInt() and 0xFF) shl 8)
                    val updated = applySample(
                        existing, types[i], values[i].toInt() and 0xFFFF,
                        srcBits, dstBitDepth, dstMax, hotScale, hasHotScale,
                    )
                    arr[off] = updated.toByte()
                    arr[off + 1] = (updated ushr 8).toByte()
                    applied++
                }
            } else {
                for (i in startIdx until endIdx) {
                    val dx = xs[i] + offsetX
                    if (dx < 0 || dx >= width) continue
                    val dy = ys[i] + offsetY
                    val relOff = dy * strideBytes + dx
                    if (relOff < 0 || relOff >= limit) continue
                    val off = base + relOff
                    val existing = arr[off].toInt() and 0xFF
                    val updated = applySample(
                        existing, types[i], values[i].toInt() and 0xFFFF,
                        srcBits, dstBitDepth, dstMax, hotScale, hasHotScale,
                    )
                    arr[off] = updated.toByte()
                    applied++
                }
            }
            return applied
        }

        // Direct ByteBuffer path (zero allocations, preserves position/limit/order)
        if (bytesPerPixel == 2) {
            for (i in startIdx until endIdx) {
                val dx = xs[i] + offsetX
                if (dx < 0 || dx >= width) continue
                val dy = ys[i] + offsetY
                val relOff = dy * strideBytes + dx * 2
                if (relOff < 0 || relOff + 1 >= limit) continue
                val existing = (buffer.get(relOff).toInt() and 0xFF) or ((buffer.get(relOff + 1).toInt() and 0xFF) shl 8)
                val updated = applySample(
                    existing, types[i], values[i].toInt() and 0xFFFF,
                    srcBits, dstBitDepth, dstMax, hotScale, hasHotScale,
                )
                buffer.put(relOff, updated.toByte())
                buffer.put(relOff + 1, (updated ushr 8).toByte())
                applied++
            }
        } else {
            for (i in startIdx until endIdx) {
                val dx = xs[i] + offsetX
                if (dx < 0 || dx >= width) continue
                val dy = ys[i] + offsetY
                val relOff = dy * strideBytes + dx
                if (relOff < 0 || relOff >= limit) continue
                val existing = buffer.get(relOff).toInt() and 0xFF
                val updated = applySample(
                    existing, types[i], values[i].toInt() and 0xFFFF,
                    srcBits, dstBitDepth, dstMax, hotScale, hasHotScale,
                )
                buffer.put(relOff, updated.toByte())
                applied++
            }
        }
        return applied
    }

    /**
     * Injects defects zero-copy in-place into a horizontal strip `[firstRow, firstRow + rowCount)`
     * of a strided `u16 LE` Bayer frame (such as `RECC_S` `renderStillBayerStrip`).
     *
     * Uses [CmosDefectModel.rowOffsets] for `O(1)` strip slice lookup and touches only the defects
     * inside `[firstRow, firstRow + rowCount)`.
     *
     * @return number of defective coordinates written in this strip.
     */
    @JvmStatic
    fun injectIntoU16LeStrip(
        model: CmosDefectModel,
        strip: ByteArray,
        width: Int,
        strideBytes: Int,
        firstRow: Int,
        rowCount: Int,
        dstBitDepth: Int,
        offsetX: Int = model.obOffsetX,
        offsetY: Int = model.obOffsetY,
        iso: Int = 100,
    ): Int {
        if (model.isEmpty || width <= 0 || rowCount <= 0 || strideBytes < width * 2) return 0
        require(dstBitDepth in CmosDefectConfig.MIN_BIT_DEPTH..CmosDefectConfig.MAX_BIT_DEPTH) {
            "Unsupported dstBitDepth $dstBitDepth"
        }
        val minModelY = (firstRow - offsetY).coerceAtLeast(0)
        val maxModelYExclusive = (firstRow + rowCount - offsetY).coerceAtMost(model.sensorHeight)
        if (minModelY >= maxModelYExclusive) return 0

        val startIdx = model.rowOffsets[minModelY]
        val endIdx = model.rowOffsets[maxModelYExclusive]
        if (startIdx >= endIdx) return 0

        val xs = model.xs
        val ys = model.ys
        val types = model.types
        val values = model.values
        val srcBits = model.bitDepth
        val dstMax = (1 shl dstBitDepth) - 1
        val hotScale = effectiveHotScale(model, iso)
        val hasHotScale = hotScale != 1.0

        var applied = 0
        for (i in startIdx until endIdx) {
            val dx = xs[i] + offsetX
            if (dx < 0 || dx >= width) continue
            val stripRow = ys[i] + offsetY - firstRow
            if (stripRow < 0 || stripRow >= rowCount) continue
            val off = stripRow * strideBytes + dx * 2
            if (off < 0 || off + 1 >= strip.size) continue
            val existing = (strip[off].toInt() and 0xFF) or ((strip[off + 1].toInt() and 0xFF) shl 8)
            val updated = applySample(
                existing, types[i], values[i].toInt() and 0xFFFF,
                srcBits, dstBitDepth, dstMax, hotScale, hasHotScale,
            )
            strip[off] = updated.toByte()
            strip[off + 1] = (updated ushr 8).toByte()
            applied++
        }
        return applied
    }

    /**
     * Injects defects directly into a guest DDR raw Bayer buffer via [DmaMemory] (zero-copy via
     * [DirectGuestRamPort] `MemorySegment` when available, otherwise surgical 2-byte DMA writes).
     *
     * @return number of defective coordinates written.
     */
    @JvmStatic
    fun injectIntoDmaMemory(
        model: CmosDefectModel,
        memory: DmaMemory,
        baseAddr: Long,
        width: Int,
        height: Int,
        strideBytes: Int,
        dstBitDepth: Int = model.bitDepth,
        offsetX: Int = model.obOffsetX,
        offsetY: Int = model.obOffsetY,
        iso: Int = 100,
    ): Int {
        if (model.isEmpty || width <= 0 || height <= 0 || strideBytes < width * 2) return 0
        require(dstBitDepth in CmosDefectConfig.MIN_BIT_DEPTH..CmosDefectConfig.MAX_BIT_DEPTH) {
            "Unsupported dstBitDepth $dstBitDepth"
        }
        val minRowY = (-offsetY).coerceAtLeast(0)
        val maxRowYExclusive = (height - offsetY).coerceAtMost(model.sensorHeight)
        if (minRowY >= maxRowYExclusive) return 0

        val startIdx = model.rowOffsets[minRowY]
        val endIdx = model.rowOffsets[maxRowYExclusive]
        if (startIdx >= endIdx) return 0

        val totalSpan = (height - 1L) * strideBytes.toLong() + width.toLong() * 2L
        val xs = model.xs
        val ys = model.ys
        val types = model.types
        val values = model.values
        val srcBits = model.bitDepth
        val dstMax = (1 shl dstBitDepth) - 1
        val hotScale = effectiveHotScale(model, iso)
        val hasHotScale = hotScale != 1.0

        val directRam = memory as? DirectGuestRamPort
        val directSeg = directRam?.sliceDirect(baseAddr, totalSpan, write = true)
        if (directSeg != null) {
            val layout = ValueLayout.JAVA_SHORT_UNALIGNED.withOrder(ByteOrder.LITTLE_ENDIAN)
            var applied = 0
            for (i in startIdx until endIdx) {
                val dx = xs[i] + offsetX
                if (dx < 0 || dx >= width) continue
                val dy = ys[i] + offsetY
                val byteOff = dy.toLong() * strideBytes.toLong() + dx.toLong() * 2L
                if (byteOff < 0L || byteOff + 2L > totalSpan) continue
                val existing = directSeg.get(layout, byteOff).toInt() and 0xFFFF
                val updated = applySample(
                    existing, types[i], values[i].toInt() and 0xFFFF,
                    srcBits, dstBitDepth, dstMax, hotScale, hasHotScale,
                )
                directSeg.set(layout, byteOff, updated.toShort())
                applied++
            }
            if (applied > 0) {
                directRam.notifyDirectWrite(baseAddr, totalSpan)
            }
            return applied
        }

        // Non-direct DmaMemory fallback: single reusable 2-byte scratch buffer, O(N) surgical writes
        val scratch = ByteBuffer.allocate(2).order(ByteOrder.LITTLE_ENDIAN)
        var applied = 0
        for (i in startIdx until endIdx) {
            val dx = xs[i] + offsetX
            if (dx < 0 || dx >= width) continue
            val dy = ys[i] + offsetY
            val addr = baseAddr + dy.toLong() * strideBytes.toLong() + dx.toLong() * 2L
            scratch.clear()
            memory.read(addr, scratch)
            val existing = (scratch.get(0).toInt() and 0xFF) or ((scratch.get(1).toInt() and 0xFF) shl 8)
            val updated = applySample(
                existing, types[i], values[i].toInt() and 0xFFFF,
                srcBits, dstBitDepth, dstMax, hotScale, hasHotScale,
            )
            scratch.clear()
            scratch.put(0, updated.toByte())
            scratch.put(1, (updated ushr 8).toByte())
            scratch.limit(2)
            memory.write(addr, scratch)
            applied++
        }
        return applied
    }

    /**
     * Projects a full-resolution defect map onto a lower-resolution LiveView `u16 LE` Bayer
     * [ByteBuffer] while preserving each photosite's exact 2x2 Bayer phase `(x & 1, y & 1)`.
     *
     * Used only for LiveView preview when `model.sensorWidth != dstWidth || model.sensorHeight != dstHeight`;
     * full-resolution still capture uses exact 1:1 [injectIntoU16LeStrip] / [injectInPlace].
     */
    @JvmStatic
    fun injectProjectedU16Le(
        model: CmosDefectModel,
        buffer: ByteBuffer,
        dstWidth: Int,
        dstHeight: Int,
        dstBitDepth: Int = 16,
        iso: Int = 100,
    ): Int {
        if (model.isEmpty || dstWidth < 2 || dstHeight < 2) return 0
        if (model.sensorWidth == dstWidth && model.sensorHeight == dstHeight) {
            return injectInPlace(model, buffer, dstWidth, dstHeight, dstBitDepth, offsetX = 0, offsetY = 0, iso = iso)
        }
        val xs = model.xs
        val ys = model.ys
        val types = model.types
        val values = model.values
        val srcW = model.sensorWidth.toLong()
        val srcH = model.sensorHeight.toLong()
        val dstHalfW = (dstWidth / 2).toLong().coerceAtLeast(1L)
        val dstHalfH = (dstHeight / 2).toLong().coerceAtLeast(1L)
        val srcBits = model.bitDepth
        val dstMax = (1 shl dstBitDepth) - 1
        val hotScale = effectiveHotScale(model, iso)
        val hasHotScale = hotScale != 1.0
        val strideBytes = dstWidth * 2
        val limit = buffer.limit()

        var applied = 0
        if (buffer.hasArray()) {
            val arr = buffer.array()
            val base = buffer.arrayOffset()
            for (i in xs.indices) {
                val sx = xs[i]
                val sy = ys[i]
                val dx = (((sx.toLong() * dstHalfW) / srcW).toInt() * 2 + (sx and 1)).coerceIn(0, dstWidth - 1)
                val dy = (((sy.toLong() * dstHalfH) / srcH).toInt() * 2 + (sy and 1)).coerceIn(0, dstHeight - 1)
                val relOff = dy * strideBytes + dx * 2
                if (relOff < 0 || relOff + 1 >= limit) continue
                val off = base + relOff
                val existing = (arr[off].toInt() and 0xFF) or ((arr[off + 1].toInt() and 0xFF) shl 8)
                val updated = applySample(
                    existing, types[i], values[i].toInt() and 0xFFFF,
                    srcBits, dstBitDepth, dstMax, hotScale, hasHotScale,
                )
                arr[off] = updated.toByte()
                arr[off + 1] = (updated ushr 8).toByte()
                applied++
            }
            return applied
        }

        for (i in xs.indices) {
            val sx = xs[i]
            val sy = ys[i]
            val dx = (((sx.toLong() * dstHalfW) / srcW).toInt() * 2 + (sx and 1)).coerceIn(0, dstWidth - 1)
            val dy = (((sy.toLong() * dstHalfH) / srcH).toInt() * 2 + (sy and 1)).coerceIn(0, dstHeight - 1)
            val relOff = dy * strideBytes + dx * 2
            if (relOff < 0 || relOff + 1 >= limit) continue
            val existing = (buffer.get(relOff).toInt() and 0xFF) or ((buffer.get(relOff + 1).toInt() and 0xFF) shl 8)
            val updated = applySample(
                existing, types[i], values[i].toInt() and 0xFFFF,
                srcBits, dstBitDepth, dstMax, hotScale, hasHotScale,
            )
            buffer.put(relOff, updated.toByte())
            buffer.put(relOff + 1, (updated ushr 8).toByte())
            applied++
        }
        return applied
    }
}
