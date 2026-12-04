package com.github.nyabanban.fuji.emulator.components.isp

import com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import java.lang.foreign.MemorySegment
import java.lang.foreign.ValueLayout
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.stream.IntStream

/** Packs one RECC_S destination strip into the 10-bit 2x2 Y0L2 layout consumed by RESZ. */
internal class ReccMovieTiles {
    private var xOffsets = IntArray(0)
    private var xYyuvLumaOffsets = IntArray(0)
    private var xYyuvPairOffsets = IntArray(0)
    private var mapSourceWidth = 0
    private var rowInts = IntArray(0)
    private var stripInts = IntArray(0)
    private var rowBytes = ByteArray(0)

    fun write(
        memory: DmaMemory, base: Long, width: Int, frameHeight: Int, firstRow: Int, rows: Int, stride: Int,
        source: ByteArray, sourceW: Int, sourceH: Int, extendBottom: Boolean = false,
        sourceStride: Int = sourceW * 2, sourceIsYyuv422: Boolean = false,
    ): Boolean {
        if (width !in 2..16384 || width % 2 != 0 || firstRow < 0 || firstRow % 2 != 0 ||
            frameHeight !in 2..16384 || rows !in 1..frameHeight || firstRow > frameHeight - rows ||
            stride !in width * 4..0x3ffff || sourceW < 2 || sourceW % 2 != 0 || sourceH < 1 ||
            sourceStride < sourceW * 2 ||
            source.size.toLong() < (sourceH - 1L) * sourceStride + sourceW * 2L) return false
        if (extendBottom && firstRow + rows != frameHeight) return false
        // The firmware programs RESZ to consume the complete 16-line surface envelope.
        val outputRows = if (extendBottom) ((frameHeight + 15) and -16) - firstRow else rows
        val rowSize = width * 4
        val start = base + (firstRow / 2L) * stride
        val span = ((outputRows - 1L) / 2) * stride + rowSize
        if (base <= 0L || start !in 0L..(1L shl 34) - span) return false
        try {
            memory.check(start, span, true)
        } catch (_: IllegalArgumentException) {
            return false
        }
        val oneToOneX = width == sourceW
        if (!oneToOneX && (xOffsets.size != width || mapSourceWidth != sourceW)) {
            xOffsets = IntArray(width) { x -> (x.toLong() * sourceW / width).toInt() * 2 }
            xYyuvLumaOffsets = IntArray(width) { x ->
                val sx = (x.toLong() * sourceW / width).toInt()
                ((sx and -2) shl 1) + (sx and 1)
            }
            xYyuvPairOffsets = IntArray(width ushr 1) { p ->
                val sx = ((p.toLong() shl 1) * sourceW / width).toInt()
                (sx and -2) shl 1
            }
            mapSourceWidth = sourceW
        }
        val xMap = xOffsets
        val xLumaMap = xYyuvLumaOffsets
        val xPairMap = xYyuvPairOffsets
        val direct = (memory as? DirectGuestRamPort)?.sliceDirect(start, span, write = true)
        if (direct != null && NativeIspSimdBridge.isPackReccMovieStripAvailable &&
            NativeIspSimdBridge.packReccMovieStrip(
                src = MemorySegment.ofArray(source),
                dst = direct,
                srcW = sourceW,
                srcH = sourceH,
                srcStride = sourceStride,
                srcIsYyuv422 = sourceIsYyuv422,
                width = width,
                frameHeight = frameHeight,
                firstRow = firstRow,
                rows = rows,
                outputRows = outputRows,
                dstStride = stride,
            )
        ) {
            memory.notifyDirectWrite(start, span)
            return true
        }
        val tilePairs = (outputRows + 1) ushr 1
        val maxActiveRow = firstRow + rows - 1
        val srcRowBytes = sourceStride

        if (direct != null && tilePairs >= 16 && outputRows.toLong() * width.toLong() >= PARALLEL_PIXEL_THRESHOLD) {
            val stripes = minOf(tilePairs / 8, Runtime.getRuntime().availableProcessors().coerceIn(1, 8))
            if (stripes > 1) {
                val needed = tilePairs * width
                if (stripInts.size < needed) stripInts = IntArray(needed)
                val packed = stripInts
                // Pack on worker threads strictly into heap IntArray (never touch confined MemorySegment off-owner).
                IntStream.range(0, stripes).parallel().forEach { s ->
                    val pStart = (s * tilePairs) / stripes
                    val pEnd = ((s + 1) * tilePairs) / stripes
                    var prevTop = -1
                    var prevBottom = -1
                    var prevDstOff = -1
                    for (p in pStart until pEnd) {
                        val y = p shl 1
                        val top = (minOf(firstRow + y, maxActiveRow).toLong() * sourceH / frameHeight).toInt() * srcRowBytes
                        val bottom = (minOf(firstRow + y + 1, maxActiveRow).toLong() * sourceH / frameHeight).toInt() * srcRowBytes
                        val dstOff = p * width
                        if (top == prevTop && bottom == prevBottom && prevDstOff >= 0) {
                            System.arraycopy(packed, prevDstOff, packed, dstOff, width)
                        } else {
                            packRowInts(source, top, bottom, width, oneToOneX, sourceIsYyuv422, xMap, xLumaMap, xPairMap, packed, dstOff)
                            prevTop = top
                            prevBottom = bottom
                            prevDstOff = dstOff
                        }
                    }
                }
                if (stride == rowSize) {
                    MemorySegment.copy(packed, 0, direct, LE_INT, 0L, needed)
                } else {
                    for (p in 0 until tilePairs) {
                        MemorySegment.copy(packed, p * width, direct, LE_INT, p.toLong() * stride.toLong(), width)
                    }
                }
                memory.notifyDirectWrite(start, span)
                return true
            }
        }

        if (direct != null) {
            if (rowInts.size < width) rowInts = IntArray(width)
            val ints = rowInts
            var previousTop = -1
            var previousBottom = -1
            for (y in 0 until outputRows step 2) {
                val top = (minOf(firstRow + y, maxActiveRow).toLong() * sourceH / frameHeight).toInt() * srcRowBytes
                val bottom = (minOf(firstRow + y + 1, maxActiveRow).toLong() * sourceH / frameHeight).toInt() * srcRowBytes
                if (top != previousTop || bottom != previousBottom) {
                    packRowInts(source, top, bottom, width, oneToOneX, sourceIsYyuv422, xMap, xLumaMap, xPairMap, ints, 0)
                    previousTop = top
                    previousBottom = bottom
                }
                MemorySegment.copy(ints, 0, direct, LE_INT, (y / 2L) * stride.toLong(), width)
            }
            memory.notifyDirectWrite(start, span)
            return true
        }

        if (rowBytes.size < rowSize) rowBytes = ByteArray(rowSize)
        if (rowInts.size < width) rowInts = IntArray(width)
        val ints = rowInts
        val row = ByteBuffer.wrap(rowBytes, 0, rowSize).order(ByteOrder.LITTLE_ENDIAN)
        var previousTop = -1
        var previousBottom = -1
        for (y in 0 until outputRows step 2) {
            val top = (minOf(firstRow + y, maxActiveRow).toLong() * sourceH / frameHeight).toInt() * srcRowBytes
            val bottom = (minOf(firstRow + y + 1, maxActiveRow).toLong() * sourceH / frameHeight).toInt() * srcRowBytes
            if (top != previousTop || bottom != previousBottom) {
                packRowInts(source, top, bottom, width, oneToOneX, sourceIsYyuv422, xMap, xLumaMap, xPairMap, ints, 0)
                row.rewind()
                for (i in 0 until width) row.putInt(ints[i])
                previousTop = top
                previousBottom = bottom
            }
            val offset = (y / 2L) * stride
            row.rewind()
            memory.write(start + offset, row)
        }
        return true
    }

    /**
     * Thread-safe off-owner RECC_S Y0L2 packer operating solely on a pre-checked and pre-sliced
     * destination [directDst] and packed source [source] [MemorySegment], touching no [DmaMemory]
     * or owner-confined state. Caller must invoke [DmaMemory] validation and `notifyDirectWrite`
     * on the emulation owner thread.
     */
    fun writeDirectPreSliced(
        directDst: MemorySegment,
        width: Int,
        frameHeight: Int,
        firstRow: Int,
        rows: Int,
        stride: Int,
        source: MemorySegment,
        sourceW: Int,
        sourceH: Int,
        extendBottom: Boolean = false,
        sourceStride: Int = sourceW * 2,
        sourceIsYyuv422: Boolean = false,
    ): Boolean {
        val requiredSrc = (sourceH - 1L) * sourceStride.toLong() + sourceW * 2L
        if (width !in 2..16384 || width % 2 != 0 || firstRow < 0 || firstRow % 2 != 0 ||
            frameHeight !in 2..16384 || rows !in 1..frameHeight || firstRow > frameHeight - rows ||
            stride !in width * 4..0x3ffff || sourceW < 2 || sourceW % 2 != 0 || sourceH < 1 ||
            sourceStride < sourceW * 2 || source.byteSize() < requiredSrc ||
            !NativeIspSimdBridge.isPackReccMovieStripAvailable) {
            return false
        }
        if (extendBottom && firstRow + rows != frameHeight) return false
        val outputRows = if (extendBottom) ((frameHeight + 15) and -16) - firstRow else rows
        val requiredDst = ((outputRows - 1L) / 2) * stride + width * 4L
        if (directDst.byteSize() < requiredDst) return false
        return NativeIspSimdBridge.packReccMovieStrip(
            src = source,
            dst = directDst,
            srcW = sourceW,
            srcH = sourceH,
            srcStride = sourceStride,
            srcIsYyuv422 = sourceIsYyuv422,
            width = width,
            frameHeight = frameHeight,
            firstRow = firstRow,
            rows = rows,
            outputRows = outputRows,
            dstStride = stride,
        )
    }

    /**
     * Zero-copy direct guest-RAM-to-guest-RAM strip packer reading directly from an off-heap
     * [source] [MemorySegment] (no 1.18 MiB heap bounce into a ByteArray). Falls back cleanly
     * to [write] if native SIMD or [DirectGuestRamPort] is unavailable.
     */
    fun writeDirect(
        memory: DmaMemory, base: Long, width: Int, frameHeight: Int, firstRow: Int, rows: Int, stride: Int,
        source: MemorySegment, sourceW: Int, sourceH: Int, extendBottom: Boolean = false,
        sourceStride: Int = sourceW * 2, sourceIsYyuv422: Boolean = false,
    ): Boolean {
        val requiredSrc = (sourceH - 1L) * sourceStride.toLong() + sourceW * 2L
        if (width !in 2..16384 || width % 2 != 0 || firstRow < 0 || firstRow % 2 != 0 ||
            frameHeight !in 2..16384 || rows !in 1..frameHeight || firstRow > frameHeight - rows ||
            stride !in width * 4..0x3ffff || sourceW < 2 || sourceW % 2 != 0 || sourceH < 1 ||
            sourceStride < sourceW * 2 || source.byteSize() < requiredSrc) return false
        if (extendBottom && firstRow + rows != frameHeight) return false
        val outputRows = if (extendBottom) ((frameHeight + 15) and -16) - firstRow else rows
        val rowSize = width * 4
        val start = base + (firstRow / 2L) * stride
        val span = ((outputRows - 1L) / 2) * stride + rowSize
        if (base <= 0L || start !in 0L..(1L shl 34) - span) return false
        try {
            memory.check(start, span, true)
        } catch (_: IllegalArgumentException) {
            return false
        }
        val direct = (memory as? DirectGuestRamPort)?.sliceDirect(start, span, write = true)
        if (direct != null && writeDirectPreSliced(
                directDst = direct,
                width = width,
                frameHeight = frameHeight,
                firstRow = firstRow,
                rows = rows,
                stride = stride,
                source = source,
                sourceW = sourceW,
                sourceH = sourceH,
                extendBottom = extendBottom,
                sourceStride = sourceStride,
                sourceIsYyuv422 = sourceIsYyuv422,
            )
        ) {
            memory.notifyDirectWrite(start, span)
            return true
        }
        if (requiredSrc > Int.MAX_VALUE.toLong()) return false
        val len = requiredSrc.toInt()
        if (directFallbackScratch.size < len) directFallbackScratch = ByteArray(len)
        MemorySegment.copy(source, ValueLayout.JAVA_BYTE, 0L, directFallbackScratch, 0, len)
        return write(
            memory, base, width, frameHeight, firstRow, rows, stride,
            directFallbackScratch, sourceW, sourceH, extendBottom, sourceStride, sourceIsYyuv422,
        )
    }

    private var directFallbackScratch = ByteArray(0)

    private companion object {
        private const val PARALLEL_PIXEL_THRESHOLD = 65_536L
        private val LE_INT = ValueLayout.JAVA_INT_UNALIGNED.withOrder(ByteOrder.LITTLE_ENDIAN)

        private fun packRowInts(
            source: ByteArray,
            top: Int,
            bottom: Int,
            width: Int,
            oneToOneX: Boolean,
            sourceIsYyuv422: Boolean,
            xOffsets: IntArray,
            xYyuvLumaOffsets: IntArray,
            xYyuvPairOffsets: IntArray,
            outInts: IntArray,
            outBase: Int,
        ) {
            val sameRow = top == bottom
            if (sourceIsYyuv422) {
                if (oneToOneX) {
                    var x = 0
                    if (sameRow) {
                        while (x < width) {
                            val ti = top + (x shl 1)
                            val yPair = ((source[ti].toInt() and 255) shl 2) or ((source[ti + 1].toInt() and 255) shl 22)
                            outInts[outBase + x] = yPair or ((source[ti + 2].toInt() and 255) shl 12)
                            outInts[outBase + x + 1] = yPair or ((source[ti + 3].toInt() and 255) shl 12)
                            x += 2
                        }
                    } else {
                        while (x < width) {
                            val off = x shl 1
                            val ti = top + off
                            val bi = bottom + off
                            val cb = ((source[ti + 2].toInt() and 255) + (source[bi + 2].toInt() and 255) + 1) ushr 1
                            val cr = ((source[ti + 3].toInt() and 255) + (source[bi + 3].toInt() and 255) + 1) ushr 1
                            outInts[outBase + x] = ((source[ti].toInt() and 255) shl 2) or (cb shl 12) or ((source[ti + 1].toInt() and 255) shl 22)
                            outInts[outBase + x + 1] = ((source[bi].toInt() and 255) shl 2) or (cr shl 12) or ((source[bi + 1].toInt() and 255) shl 22)
                            x += 2
                        }
                    }
                } else {
                    var x = 0
                    var p = 0
                    if (sameRow) {
                        while (x < width) {
                            val l0 = xYyuvLumaOffsets[x]
                            val l1 = xYyuvLumaOffsets[x + 1]
                            val pair = xYyuvPairOffsets[p++]
                            val yPair = ((source[top + l0].toInt() and 255) shl 2) or ((source[top + l1].toInt() and 255) shl 22)
                            outInts[outBase + x] = yPair or ((source[top + pair + 2].toInt() and 255) shl 12)
                            outInts[outBase + x + 1] = yPair or ((source[top + pair + 3].toInt() and 255) shl 12)
                            x += 2
                        }
                    } else {
                        while (x < width) {
                            val l0 = xYyuvLumaOffsets[x]
                            val l1 = xYyuvLumaOffsets[x + 1]
                            val pair = xYyuvPairOffsets[p++]
                            val cb = ((source[top + pair + 2].toInt() and 255) + (source[bottom + pair + 2].toInt() and 255) + 1) ushr 1
                            val cr = ((source[top + pair + 3].toInt() and 255) + (source[bottom + pair + 3].toInt() and 255) + 1) ushr 1
                            outInts[outBase + x] = ((source[top + l0].toInt() and 255) shl 2) or (cb shl 12) or ((source[top + l1].toInt() and 255) shl 22)
                            outInts[outBase + x + 1] = ((source[bottom + l0].toInt() and 255) shl 2) or (cr shl 12) or ((source[bottom + l1].toInt() and 255) shl 22)
                            x += 2
                        }
                    }
                }
                return
            }
            if (oneToOneX) {
                var x = 0
                if (sameRow) {
                    while (x < width) {
                        val ti = top + (x shl 1)
                        val yPair = ((source[ti + 1].toInt() and 255) shl 2) or ((source[ti + 3].toInt() and 255) shl 22)
                        outInts[outBase + x] = yPair or ((source[ti].toInt() and 255) shl 12)
                        outInts[outBase + x + 1] = yPair or ((source[ti + 2].toInt() and 255) shl 12)
                        x += 2
                    }
                } else {
                    while (x < width) {
                        val off = x shl 1
                        val ti = top + off
                        val bi = bottom + off
                        val cb = ((source[ti].toInt() and 255) + (source[bi].toInt() and 255) + 1) ushr 1
                        val cr = ((source[ti + 2].toInt() and 255) + (source[bi + 2].toInt() and 255) + 1) ushr 1
                        outInts[outBase + x] = ((source[ti + 1].toInt() and 255) shl 2) or (cb shl 12) or ((source[ti + 3].toInt() and 255) shl 22)
                        outInts[outBase + x + 1] = ((source[bi + 1].toInt() and 255) shl 2) or (cr shl 12) or ((source[bi + 3].toInt() and 255) shl 22)
                        x += 2
                    }
                }
            } else {
                var x = 0
                if (sameRow) {
                    while (x < width) {
                        val left = xOffsets[x]
                        val right = xOffsets[x + 1]
                        val pair = left and -4
                        val yPair = ((source[top + left + 1].toInt() and 255) shl 2) or ((source[top + right + 1].toInt() and 255) shl 22)
                        outInts[outBase + x] = yPair or ((source[top + pair].toInt() and 255) shl 12)
                        outInts[outBase + x + 1] = yPair or ((source[top + pair + 2].toInt() and 255) shl 12)
                        x += 2
                    }
                } else {
                    while (x < width) {
                        val left = xOffsets[x]
                        val right = xOffsets[x + 1]
                        val pair = left and -4
                        val cb = ((source[top + pair].toInt() and 255) + (source[bottom + pair].toInt() and 255) + 1) ushr 1
                        val cr = ((source[top + pair + 2].toInt() and 255) + (source[bottom + pair + 2].toInt() and 255) + 1) ushr 1
                        outInts[outBase + x] = ((source[top + left + 1].toInt() and 255) shl 2) or (cb shl 12) or ((source[top + right + 1].toInt() and 255) shl 22)
                        outInts[outBase + x + 1] = ((source[bottom + left + 1].toInt() and 255) shl 2) or (cr shl 12) or ((source[bottom + right + 1].toInt() and 255) shl 22)
                        x += 2
                    }
                }
            }
        }
    }
}
