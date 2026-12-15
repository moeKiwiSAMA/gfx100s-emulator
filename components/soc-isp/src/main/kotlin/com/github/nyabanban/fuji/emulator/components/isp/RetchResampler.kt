package com.github.nyabanban.fuji.emulator.components.isp

import com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import java.lang.foreign.MemorySegment
import java.lang.foreign.ValueLayout
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.stream.IntStream

/** The single-source RETCH route used by the movie recorder before its thumbnail JPEG submission. */
internal object RetchResampler {
    private const val PARALLEL_PIXEL_THRESHOLD = 32_768L
    private const val PARALLEL_STRIP_ROWS = 64
    private val LE_INT = ValueLayout.JAVA_INT_UNALIGNED.withOrder(ByteOrder.LITTLE_ENDIAN)

    fun execute(words: LongArray, memory: DmaMemory?): Boolean {
        val format = words[0x08 / 4]
        val tiled = format == 0x0003_0000L
        if (memory == null || (!tiled && format != 0L) || words[0x50 / 4] != 0L) return false
        val src = ((words[0x14 / 4] and 3L) shl 32) or (words[0x10 / 4] and 0xFFFF_FFFFL)
        val dst = ((words[0x34 / 4] and 3L) shl 32) or (words[0x30 / 4] and 0xFFFF_FFFFL)
        val srcW = words[0x24 / 4].toInt() and 0x3fff
        val srcH = (words[0x24 / 4].toInt() ushr 16) and 0x3fff
        val dstW = words[0x44 / 4].toInt() and 0x3fff
        val dstH = (words[0x44 / 4].toInt() ushr 16) and 0x3fff
        val srcStride = words[0x20 / 4].toInt() and 0xffff
        val dstStride = words[0x40 / 4].toInt() and 0xffff
        val srcRowBytes = ((srcW + 1) / 2) * if (tiled) 8 else 4
        val dstRowBytes = dstW * 2
        if (src == 0L || dst == 0L || srcW == 0 || srcH == 0 || dstW == 0 || dstH == 0 ||
            dstW % 2 != 0 || srcStride < srcRowBytes || dstStride < dstRowBytes || words[0x48 / 4] != 0L) return false
        val stepX = words[0x5c / 4]
        val stepY = words[0x70 / 4]
        if (stepX == 0L || stepY == 0L) return false
        val originX = words[0x68 / 4]
        val originY = words[0x78 / 4]

        val srcRows = if (tiled) (srcH + 1) / 2 else srcH
        val srcSpan = (srcRows - 1L) * srcStride + srcRowBytes
        val dstSpan = (dstH - 1L) * dstStride + dstRowBytes
        try {
            memory.check(src, srcSpan, false)
            memory.check(dst, dstSpan, true)
        } catch (_: IllegalArgumentException) {
            return false
        }

        val direct = memory as? DirectGuestRamPort
        val mappedSrcSeg = direct?.sliceDirect(src, srcSpan, false)
        val mappedDstSeg = direct?.sliceDirect(dst, dstSpan, true)

        if (mappedSrcSeg != null && mappedDstSeg != null &&
            NativeIspSimdBridge.retchResampleMt(
                src = mappedSrcSeg,
                dst = mappedDstSeg,
                tiled = tiled,
                srcW = srcW,
                srcH = srcH,
                srcStride = srcStride,
                dstW = dstW,
                dstH = dstH,
                dstStride = dstStride,
                originX = originX,
                originY = originY,
                stepX = stepX,
                stepY = stepY,
            )
        ) {
            direct.notifyDirectWrite(dst, dstSpan)
            return true
        }

        // Geometry registers hold counts. Origins are Q16 pixel centres, including the
        // half-pixel phase on the cascaded 2:1 passes and quarter-pixel phase on the 3:2 pass.
        val lastX = srcW - 1
        val lastY = srcH - 1
        val maxXQ16 = lastX.toLong() shl 16
        val maxYQ16 = lastY.toLong() shl 16
        val xLeft = IntArray(dstW)
        val xRight = IntArray(dstW)
        val xFx = IntArray(dstW)
        for (x in 0 until dstW) {
            val sx = minOf(originX + x * stepX, maxXQ16)
            val l = (sx ushr 16).toInt()
            xLeft[x] = l
            xRight[x] = minOf(l + 1, lastX)
            xFx[x] = ((sx ushr 8) and 255L).toInt()
        }

        val pixels = dstW.toLong() * dstH.toLong()
        val parallelThreads = if (pixels >= PARALLEL_PIXEL_THRESHOLD && dstH >= 16) {
            Runtime.getRuntime().availableProcessors().coerceIn(1, 8)
        } else {
            1
        }

        // Owner-thread-safe parallel strip pipeline:
        // Stage all required physical source rows for a 64-row output strip into heap arrays on the
        // owner thread (so confined Arena MemorySegments are NEVER touched off-owner), resample
        // the strip across worker threads, then write the output strip back on the owner thread.
        if (parallelThreads > 1) {
            executeParallelStrips(
                tiled = tiled,
                memory = memory,
                src = src,
                dst = dst,
                mappedSrcSeg = mappedSrcSeg,
                mappedDstSeg = mappedDstSeg,
                srcW = srcW,
                srcH = srcH,
                srcStride = srcStride,
                dstStride = dstStride,
                srcRowBytes = srcRowBytes,
                dstRowBytes = dstRowBytes,
                dstW = dstW,
                dstH = dstH,
                lastY = lastY,
                originX = originX,
                originY = originY,
                stepX = stepX,
                stepY = stepY,
                maxYQ16 = maxYQ16,
                xLeft = xLeft,
                xRight = xRight,
                xFx = xFx,
                threads = parallelThreads,
            )
            if (mappedDstSeg != null) direct.notifyDirectWrite(dst, dstSpan)
            return true
        }

        // Single-threaded fast path (small surfaces or 1-core host)
        val srcRowIntsCount = srcRowBytes ushr 2
        val cachedPhys = IntArray(2) { -1 }
        val rowOutBytes = ByteArray(dstRowBytes)
        val rowOutBuf = ByteBuffer.wrap(rowOutBytes)
        var prevTop = -1
        var prevBottom = -1
        var prevFy = -1

        if (tiled) {
            val cachedInts = Array(2) { IntArray(srcRowIntsCount) }
            val tmpReadBuf = ByteBuffer.allocate(srcRowBytes).order(ByteOrder.LITTLE_ENDIAN)
            fun loadTiledRow(phys: Int): IntArray {
                val slot = phys and 1
                val arr = cachedInts[slot]
                if (cachedPhys[slot] != phys) {
                    if (mappedSrcSeg != null) {
                        MemorySegment.copy(mappedSrcSeg, LE_INT, phys.toLong() * srcStride.toLong(), arr, 0, srcRowIntsCount)
                    } else {
                        tmpReadBuf.clear()
                        memory.read(src + phys.toLong() * srcStride.toLong(), tmpReadBuf)
                        tmpReadBuf.clear()
                        for (i in 0 until srcRowIntsCount) arr[i] = tmpReadBuf.getInt(i shl 2)
                    }
                    cachedPhys[slot] = phys
                }
                return arr
            }
            for (y in 0 until dstH) {
                val sy = minOf(originY + y * stepY, maxYQ16)
                val top = (sy ushr 16).toInt()
                val bottom = minOf(top + 1, lastY)
                val fy = ((sy ushr 8) and 255L).toInt()
                if (top != prevTop || bottom != prevBottom || fy != prevFy) {
                    val topArr = loadTiledRow(top ushr 1)
                    val botArr = loadTiledRow(bottom ushr 1)
                    resampleTiledRow(topArr, botArr, top and 1, bottom and 1, fy, xLeft, xRight, xFx, dstW, rowOutBytes, 0)
                    prevTop = top
                    prevBottom = bottom
                    prevFy = fy
                }
                if (mappedDstSeg != null) {
                    MemorySegment.copy(rowOutBytes, 0, mappedDstSeg, ValueLayout.JAVA_BYTE, y.toLong() * dstStride.toLong(), dstRowBytes)
                } else {
                    rowOutBuf.clear()
                    memory.write(dst + y.toLong() * dstStride.toLong(), rowOutBuf)
                }
            }
        } else {
            val cachedBytes = Array(2) { ByteArray(srcRowBytes) }
            val cachedBufs = Array(2) { ByteBuffer.wrap(cachedBytes[it]) }
            fun loadLinearRow(phys: Int): ByteArray {
                val slot = phys and 1
                val arr = cachedBytes[slot]
                if (cachedPhys[slot] != phys) {
                    if (mappedSrcSeg != null) {
                        MemorySegment.copy(mappedSrcSeg, ValueLayout.JAVA_BYTE, phys.toLong() * srcStride.toLong(), arr, 0, srcRowBytes)
                    } else {
                        val b = cachedBufs[slot]
                        b.clear()
                        memory.read(src + phys.toLong() * srcStride.toLong(), b)
                    }
                    cachedPhys[slot] = phys
                }
                return arr
            }
            for (y in 0 until dstH) {
                val sy = minOf(originY + y * stepY, maxYQ16)
                val top = (sy ushr 16).toInt()
                val bottom = minOf(top + 1, lastY)
                val fy = ((sy ushr 8) and 255L).toInt()
                if (top != prevTop || bottom != prevBottom || fy != prevFy) {
                    val topArr = loadLinearRow(top)
                    val botArr = loadLinearRow(bottom)
                    resampleLinearRow(topArr, botArr, fy, xLeft, xRight, xFx, dstW, rowOutBytes, 0)
                    prevTop = top
                    prevBottom = bottom
                    prevFy = fy
                }
                if (mappedDstSeg != null) {
                    MemorySegment.copy(rowOutBytes, 0, mappedDstSeg, ValueLayout.JAVA_BYTE, y.toLong() * dstStride.toLong(), dstRowBytes)
                } else {
                    rowOutBuf.clear()
                    memory.write(dst + y.toLong() * dstStride.toLong(), rowOutBuf)
                }
            }
        }
        if (mappedDstSeg != null) direct.notifyDirectWrite(dst, dstSpan)
        return true
    }

    private fun executeParallelStrips(
        tiled: Boolean,
        memory: DmaMemory,
        src: Long,
        dst: Long,
        mappedSrcSeg: MemorySegment?,
        mappedDstSeg: MemorySegment?,
        srcW: Int,
        srcH: Int,
        srcStride: Int,
        dstStride: Int,
        srcRowBytes: Int,
        dstRowBytes: Int,
        dstW: Int,
        dstH: Int,
        lastY: Int,
        originX: Long,
        originY: Long,
        stepX: Long,
        stepY: Long,
        maxYQ16: Long,
        xLeft: IntArray,
        xRight: IntArray,
        xFx: IntArray,
        threads: Int,
    ) {
        val stripOut = ByteArray(PARALLEL_STRIP_ROWS * dstRowBytes)
        // Wave 4: When only one side (src or dst) is direct guest RAM (e.g. 102MP ImageDmaMemory
        // split banks), still run the native AVX2/AVX-512 C RETCH kernel on 64-row strips!
        if (mappedSrcSeg != null && mappedDstSeg == null && NativeIspSimdBridge.isAvailable) {
            val stripOutSeg = MemorySegment.ofArray(stripOut)
            var yBase = 0
            var allNativeOk = true
            while (yBase < dstH) {
                val stripCount = minOf(PARALLEL_STRIP_ROWS, dstH - yBase)
                if (!NativeIspSimdBridge.retchResampleMt(
                        src = mappedSrcSeg,
                        dst = stripOutSeg,
                        tiled = tiled,
                        srcW = srcW,
                        srcH = srcH,
                        srcStride = srcStride,
                        dstW = dstW,
                        dstH = stripCount,
                        dstStride = dstRowBytes,
                        originX = originX,
                        originY = originY + yBase.toLong() * stepY,
                        stepX = stepX,
                        stepY = stepY,
                    )
                ) {
                    allNativeOk = false
                    break
                }
                for (r in 0 until stripCount) {
                    val slice = ByteBuffer.wrap(stripOut, r * dstRowBytes, dstRowBytes)
                    memory.write(dst + (yBase + r).toLong() * dstStride.toLong(), slice)
                }
                yBase += stripCount
            }
            if (allNativeOk) return
        } else if (mappedSrcSeg == null && NativeIspSimdBridge.isAvailable) {
            // Case B: source is non-direct (e.g. split-bank ImageDmaMemory); stage the contiguous
            // physical row range needed by each 64-row output strip and execute native SIMD RETCH.
            val stripOutSeg = MemorySegment.ofArray(stripOut)
            var stripSrc = ByteArray(0)
            var yBase = 0
            var allNativeOk = true
            while (yBase < dstH) {
                val stripCount = minOf(PARALLEL_STRIP_ROWS, dstH - yBase)
                val syFirst = minOf(originY + yBase.toLong() * stepY, maxYQ16)
                val syLast = minOf(originY + (yBase + stripCount - 1).toLong() * stepY, maxYQ16)
                val topMin = (syFirst ushr 16).toInt()
                val botMax = minOf((syLast ushr 16).toInt() + 1, lastY)
                val physMin = if (tiled) (topMin ushr 1) else topMin
                val physMax = if (tiled) (botMax ushr 1) else botMax
                val physRows = physMax - physMin + 1
                val neededBytes = physRows.toLong() * srcRowBytes.toLong()
                if (physRows <= 0 || neededBytes > 16L * 1024L * 1024L) {
                    allNativeOk = false
                    break
                }
                if (stripSrc.size < neededBytes.toInt()) stripSrc = ByteArray(neededBytes.toInt())
                for (pr in 0 until physRows) {
                    val b = ByteBuffer.wrap(stripSrc, pr * srcRowBytes, srcRowBytes)
                    memory.read(src + (physMin + pr).toLong() * srcStride.toLong(), b)
                }
                val baseSrcY = if (tiled) (physMin shl 1) else physMin
                val localSrcH = if (tiled) minOf(srcH - baseSrcY, physRows shl 1) else physRows
                val localOriginY = originY + yBase.toLong() * stepY - (baseSrcY.toLong() shl 16)
                val dstSegForStrip = if (mappedDstSeg != null) {
                    mappedDstSeg.asSlice(yBase.toLong() * dstStride.toLong(), ((stripCount - 1).toLong() * dstStride + dstRowBytes))
                } else {
                    stripOutSeg
                }
                val dstStrideForStrip = if (mappedDstSeg != null) dstStride else dstRowBytes
                if (!NativeIspSimdBridge.retchResampleMt(
                        src = MemorySegment.ofArray(stripSrc),
                        dst = dstSegForStrip,
                        tiled = tiled,
                        srcW = srcW,
                        srcH = localSrcH,
                        srcStride = srcRowBytes,
                        dstW = dstW,
                        dstH = stripCount,
                        dstStride = dstStrideForStrip,
                        originX = originX,
                        originY = localOriginY,
                        stepX = stepX,
                        stepY = stepY,
                    )
                ) {
                    allNativeOk = false
                    break
                }
                if (mappedDstSeg == null) {
                    for (r in 0 until stripCount) {
                        val slice = ByteBuffer.wrap(stripOut, r * dstRowBytes, dstRowBytes)
                        memory.write(dst + (yBase + r).toLong() * dstStride.toLong(), slice)
                    }
                }
                yBase += stripCount
            }
            if (allNativeOk) return
        }
        val yTops = IntArray(PARALLEL_STRIP_ROWS)
        val yBots = IntArray(PARALLEL_STRIP_ROWS)
        val yFys = IntArray(PARALLEL_STRIP_ROWS)
        val topSlot = IntArray(PARALLEL_STRIP_ROWS)
        val botSlot = IntArray(PARALLEL_STRIP_ROWS)
        val maxUniquePhys = PARALLEL_STRIP_ROWS * 2
        val physIds = IntArray(maxUniquePhys)
        val srcRowIntsCount = srcRowBytes ushr 2
        val tiledPool = if (tiled) Array(maxUniquePhys) { IntArray(srcRowIntsCount) } else null
        val linearPool = if (!tiled) Array(maxUniquePhys) { ByteArray(srcRowBytes) } else null
        val tmpReadBuf = if (mappedSrcSeg == null) ByteBuffer.allocate(srcRowBytes).order(ByteOrder.LITTLE_ENDIAN) else null

        var yBase = 0
        while (yBase < dstH) {
            val stripCount = minOf(PARALLEL_STRIP_ROWS, dstH - yBase)
            var uniqueCount = 0
            fun internPhys(phys: Int): Int {
                // Physical rows are monotonically non-decreasing; check tail first in O(1).
                if (uniqueCount > 0 && physIds[uniqueCount - 1] == phys) return uniqueCount - 1
                if (uniqueCount > 1 && physIds[uniqueCount - 2] == phys) return uniqueCount - 2
                for (u in 0 until uniqueCount) {
                    if (physIds[u] == phys) return u
                }
                val idx = uniqueCount++
                physIds[idx] = phys
                if (tiled) {
                    val arr = tiledPool!![idx]
                    if (mappedSrcSeg != null) {
                        MemorySegment.copy(mappedSrcSeg, LE_INT, phys.toLong() * srcStride.toLong(), arr, 0, srcRowIntsCount)
                    } else {
                        val b = tmpReadBuf!!
                        b.clear()
                        memory.read(src + phys.toLong() * srcStride.toLong(), b)
                        b.clear()
                        for (i in 0 until srcRowIntsCount) arr[i] = b.getInt(i shl 2)
                    }
                } else {
                    val arr = linearPool!![idx]
                    if (mappedSrcSeg != null) {
                        MemorySegment.copy(mappedSrcSeg, ValueLayout.JAVA_BYTE, phys.toLong() * srcStride.toLong(), arr, 0, srcRowBytes)
                    } else {
                        val b = ByteBuffer.wrap(arr)
                        memory.read(src + phys.toLong() * srcStride.toLong(), b)
                    }
                }
                return idx
            }

            for (r in 0 until stripCount) {
                val y = yBase + r
                val sy = minOf(originY + y * stepY, maxYQ16)
                val top = (sy ushr 16).toInt()
                val bottom = minOf(top + 1, lastY)
                yTops[r] = top
                yBots[r] = bottom
                yFys[r] = ((sy ushr 8) and 255L).toInt()
                topSlot[r] = internPhys(if (tiled) (top ushr 1) else top)
                botSlot[r] = internPhys(if (tiled) (bottom ushr 1) else bottom)
            }

            val workers = minOf(threads, maxOf(1, stripCount / 4))
            if (workers > 1) {
                IntStream.range(0, workers).parallel().forEach { w ->
                    val rStart = (w * stripCount) / workers
                    val rEnd = ((w + 1) * stripCount) / workers
                    if (tiled) {
                        val pool = tiledPool!!
                        for (r in rStart until rEnd) {
                            resampleTiledRow(
                                pool[topSlot[r]], pool[botSlot[r]],
                                yTops[r] and 1, yBots[r] and 1, yFys[r],
                                xLeft, xRight, xFx, dstW, stripOut, r * dstRowBytes,
                            )
                        }
                    } else {
                        val pool = linearPool!!
                        for (r in rStart until rEnd) {
                            resampleLinearRow(
                                pool[topSlot[r]], pool[botSlot[r]], yFys[r],
                                xLeft, xRight, xFx, dstW, stripOut, r * dstRowBytes,
                            )
                        }
                    }
                }
            } else {
                if (tiled) {
                    val pool = tiledPool!!
                    for (r in 0 until stripCount) {
                        resampleTiledRow(
                            pool[topSlot[r]], pool[botSlot[r]],
                            yTops[r] and 1, yBots[r] and 1, yFys[r],
                            xLeft, xRight, xFx, dstW, stripOut, r * dstRowBytes,
                        )
                    }
                } else {
                    val pool = linearPool!!
                    for (r in 0 until stripCount) {
                        resampleLinearRow(
                            pool[topSlot[r]], pool[botSlot[r]], yFys[r],
                            xLeft, xRight, xFx, dstW, stripOut, r * dstRowBytes,
                        )
                    }
                }
            }

            if (mappedDstSeg != null) {
                if (dstStride == dstRowBytes) {
                    MemorySegment.copy(stripOut, 0, mappedDstSeg, ValueLayout.JAVA_BYTE, yBase.toLong() * dstStride.toLong(), stripCount * dstRowBytes)
                } else {
                    for (r in 0 until stripCount) {
                        MemorySegment.copy(stripOut, r * dstRowBytes, mappedDstSeg, ValueLayout.JAVA_BYTE, (yBase + r).toLong() * dstStride.toLong(), dstRowBytes)
                    }
                }
            } else {
                for (r in 0 until stripCount) {
                    val slice = ByteBuffer.wrap(stripOut, r * dstRowBytes, dstRowBytes)
                    memory.write(dst + (yBase + r).toLong() * dstStride.toLong(), slice)
                }
            }
            yBase += stripCount
        }
    }

    private fun resampleTiledRow(
        topRow: IntArray,
        botRow: IntArray,
        topOdd: Int,
        botOdd: Int,
        fy: Int,
        xLeft: IntArray,
        xRight: IntArray,
        xFx: IntArray,
        dstW: Int,
        out: ByteArray,
        outStart: Int,
    ) {
        var x = 0
        var outPos = outStart
        while (x < dstW) {
            val l0 = xLeft[x]
            val r0 = xRight[x]
            val fx0 = xFx[x]
            val tL0 = (l0 ushr 1) shl 1
            val tR0 = (r0 ushr 1) shl 1
            val shL0 = 2 + (l0 and 1) * 20
            val shR0 = 2 + (r0 and 1) * 20
            val topL0w0 = topRow[tL0]
            val topL0w1 = topRow[tL0 + 1]
            val topR0w0 = topRow[tR0]
            val topR0w1 = topRow[tR0 + 1]
            val botL0w0 = botRow[tL0]
            val botL0w1 = botRow[tL0 + 1]
            val botR0w0 = botRow[tR0]
            val botR0w1 = botRow[tR0 + 1]
            val yTL0 = ((if (topOdd == 0) topL0w0 else topL0w1) ushr shL0) and 255
            val yTR0 = ((if (topOdd == 0) topR0w0 else topR0w1) ushr shR0) and 255
            val yBL0 = ((if (botOdd == 0) botL0w0 else botL0w1) ushr shL0) and 255
            val yBR0 = ((if (botOdd == 0) botR0w0 else botR0w1) ushr shR0) and 255
            val y0p = yTL0 + (((yTR0 - yTL0) * fx0 + 128) shr 8)
            val y0q = yBL0 + (((yBR0 - yBL0) * fx0 + 128) shr 8)
            val y0 = y0p + (((y0q - y0p) * fy + 128) shr 8)

            val cbTL0 = (topL0w0 ushr 12) and 255
            val cbTR0 = (topR0w0 ushr 12) and 255
            val cbBL0 = (botL0w0 ushr 12) and 255
            val cbBR0 = (botR0w0 ushr 12) and 255
            val cb0p = cbTL0 + (((cbTR0 - cbTL0) * fx0 + 128) shr 8)
            val cb0q = cbBL0 + (((cbBR0 - cbBL0) * fx0 + 128) shr 8)
            val cb0 = cb0p + (((cb0q - cb0p) * fy + 128) shr 8)

            val crTL0 = (topL0w1 ushr 12) and 255
            val crTR0 = (topR0w1 ushr 12) and 255
            val crBL0 = (botL0w1 ushr 12) and 255
            val crBR0 = (botR0w1 ushr 12) and 255
            val cr0p = crTL0 + (((crTR0 - crTL0) * fx0 + 128) shr 8)
            val cr0q = crBL0 + (((crBR0 - crBL0) * fx0 + 128) shr 8)
            val cr0 = cr0p + (((cr0q - cr0p) * fy + 128) shr 8)

            val x1 = x + 1
            val l1 = xLeft[x1]
            val r1 = xRight[x1]
            val fx1 = xFx[x1]
            val tL1 = (l1 ushr 1) shl 1
            val tR1 = (r1 ushr 1) shl 1
            val shL1 = 2 + (l1 and 1) * 20
            val shR1 = 2 + (r1 and 1) * 20
            val topL1w0 = topRow[tL1]
            val topL1w1 = topRow[tL1 + 1]
            val topR1w0 = topRow[tR1]
            val topR1w1 = topRow[tR1 + 1]
            val botL1w0 = botRow[tL1]
            val botL1w1 = botRow[tL1 + 1]
            val botR1w0 = botRow[tR1]
            val botR1w1 = botRow[tR1 + 1]
            val yTL1 = ((if (topOdd == 0) topL1w0 else topL1w1) ushr shL1) and 255
            val yTR1 = ((if (topOdd == 0) topR1w0 else topR1w1) ushr shR1) and 255
            val yBL1 = ((if (botOdd == 0) botL1w0 else botL1w1) ushr shL1) and 255
            val yBR1 = ((if (botOdd == 0) botR1w0 else botR1w1) ushr shR1) and 255
            val y1p = yTL1 + (((yTR1 - yTL1) * fx1 + 128) shr 8)
            val y1q = yBL1 + (((yBR1 - yBL1) * fx1 + 128) shr 8)
            val y1 = y1p + (((y1q - y1p) * fy + 128) shr 8)

            val cbTL1 = (topL1w0 ushr 12) and 255
            val cbTR1 = (topR1w0 ushr 12) and 255
            val cbBL1 = (botL1w0 ushr 12) and 255
            val cbBR1 = (botR1w0 ushr 12) and 255
            val cb1p = cbTL1 + (((cbTR1 - cbTL1) * fx1 + 128) shr 8)
            val cb1q = cbBL1 + (((cbBR1 - cbBL1) * fx1 + 128) shr 8)
            val cb1 = cb1p + (((cb1q - cb1p) * fy + 128) shr 8)

            val crTL1 = (topL1w1 ushr 12) and 255
            val crTR1 = (topR1w1 ushr 12) and 255
            val crBL1 = (botL1w1 ushr 12) and 255
            val crBR1 = (botR1w1 ushr 12) and 255
            val cr1p = crTL1 + (((crTR1 - crTL1) * fx1 + 128) shr 8)
            val cr1q = crBL1 + (((crBR1 - crBL1) * fx1 + 128) shr 8)
            val cr1 = cr1p + (((cr1q - cr1p) * fy + 128) shr 8)

            out[outPos] = y0.toByte()
            out[outPos + 1] = y1.toByte()
            out[outPos + 2] = ((cb0 + cb1 + 1) ushr 1).toByte()
            out[outPos + 3] = ((cr0 + cr1 + 1) ushr 1).toByte()
            outPos += 4
            x += 2
        }
    }

    private fun resampleLinearRow(
        topRow: ByteArray,
        botRow: ByteArray,
        fy: Int,
        xLeft: IntArray,
        xRight: IntArray,
        xFx: IntArray,
        dstW: Int,
        out: ByteArray,
        outStart: Int,
    ) {
        var x = 0
        var outPos = outStart
        while (x < dstW) {
            val l0 = xLeft[x]
            val r0 = xRight[x]
            val fx0 = xFx[x]
            val pL0 = (l0 and -2) shl 1
            val pR0 = (r0 and -2) shl 1
            val yOffL0 = pL0 + (l0 and 1)
            val yOffR0 = pR0 + (r0 and 1)
            val yTL0 = topRow[yOffL0].toInt() and 255
            val yTR0 = topRow[yOffR0].toInt() and 255
            val yBL0 = botRow[yOffL0].toInt() and 255
            val yBR0 = botRow[yOffR0].toInt() and 255
            val y0p = yTL0 + (((yTR0 - yTL0) * fx0 + 128) shr 8)
            val y0q = yBL0 + (((yBR0 - yBL0) * fx0 + 128) shr 8)
            val y0 = y0p + (((y0q - y0p) * fy + 128) shr 8)

            val cbTL0 = topRow[pL0 + 2].toInt() and 255
            val cbTR0 = topRow[pR0 + 2].toInt() and 255
            val cbBL0 = botRow[pL0 + 2].toInt() and 255
            val cbBR0 = botRow[pR0 + 2].toInt() and 255
            val cb0p = cbTL0 + (((cbTR0 - cbTL0) * fx0 + 128) shr 8)
            val cb0q = cbBL0 + (((cbBR0 - cbBL0) * fx0 + 128) shr 8)
            val cb0 = cb0p + (((cb0q - cb0p) * fy + 128) shr 8)

            val crTL0 = topRow[pL0 + 3].toInt() and 255
            val crTR0 = topRow[pR0 + 3].toInt() and 255
            val crBL0 = botRow[pL0 + 3].toInt() and 255
            val crBR0 = botRow[pR0 + 3].toInt() and 255
            val cr0p = crTL0 + (((crTR0 - crTL0) * fx0 + 128) shr 8)
            val cr0q = crBL0 + (((crBR0 - crBL0) * fx0 + 128) shr 8)
            val cr0 = cr0p + (((cr0q - cr0p) * fy + 128) shr 8)

            val x1 = x + 1
            val l1 = xLeft[x1]
            val r1 = xRight[x1]
            val fx1 = xFx[x1]
            val pL1 = (l1 and -2) shl 1
            val pR1 = (r1 and -2) shl 1
            val yOffL1 = pL1 + (l1 and 1)
            val yOffR1 = pR1 + (r1 and 1)
            val yTL1 = topRow[yOffL1].toInt() and 255
            val yTR1 = topRow[yOffR1].toInt() and 255
            val yBL1 = botRow[yOffL1].toInt() and 255
            val yBR1 = botRow[yOffR1].toInt() and 255
            val y1p = yTL1 + (((yTR1 - yTL1) * fx1 + 128) shr 8)
            val y1q = yBL1 + (((yBR1 - yBL1) * fx1 + 128) shr 8)
            val y1 = y1p + (((y1q - y1p) * fy + 128) shr 8)

            val cbTL1 = topRow[pL1 + 2].toInt() and 255
            val cbTR1 = topRow[pR1 + 2].toInt() and 255
            val cbBL1 = botRow[pL1 + 2].toInt() and 255
            val cbBR1 = botRow[pR1 + 2].toInt() and 255
            val cb1p = cbTL1 + (((cbTR1 - cbTL1) * fx1 + 128) shr 8)
            val cb1q = cbBL1 + (((cbBR1 - cbBL1) * fx1 + 128) shr 8)
            val cb1 = cb1p + (((cb1q - cb1p) * fy + 128) shr 8)

            val crTL1 = topRow[pL1 + 3].toInt() and 255
            val crTR1 = topRow[pR1 + 3].toInt() and 255
            val crBL1 = botRow[pL1 + 3].toInt() and 255
            val crBR1 = botRow[pR1 + 3].toInt() and 255
            val cr1p = crTL1 + (((crTR1 - crTL1) * fx1 + 128) shr 8)
            val cr1q = crBL1 + (((crBR1 - crBL1) * fx1 + 128) shr 8)
            val cr1 = cr1p + (((cr1q - cr1p) * fy + 128) shr 8)

            out[outPos] = y0.toByte()
            out[outPos + 1] = y1.toByte()
            out[outPos + 2] = ((cb0 + cb1 + 1) ushr 1).toByte()
            out[outPos + 3] = ((cr0 + cr1 + 1) ushr 1).toByte()
            outPos += 4
            x += 2
        }
    }
}
