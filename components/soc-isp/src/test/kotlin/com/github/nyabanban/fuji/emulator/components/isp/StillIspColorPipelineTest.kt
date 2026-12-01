package com.github.nyabanban.fuji.emulator.components.isp

import kotlin.math.abs
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertTrue
import org.junit.jupiter.api.Test

/**
 * Unit tests for [IspColorPipeline.updateFromStillIspBanks] matching real GFX100S 2.13
 * Still ISP register layouts (`isp86000` DR gain / CCM / Tone LUT, `isp87000` control / YCbCr /
 * 2x2 Q10 chroma matrix, and monochrome toning).
 */
class StillIspColorPipelineTest {
    private fun packSigned13Pair(lo: Int, hi: Int): Long =
        (lo and 0x1FFF).toLong() or (((hi and 0x1FFF).toLong()) shl 16)

    private fun buildStillBanks(
        ctrl87200: Long,
        ctrl98000: Long,
        chroma534: Pair<Int, Int>,
        chroma538: Pair<Int, Int>,
        ccmDiag: Triple<Int, Int, Int> = Triple(1024, 1024, 1024),
        drGainQ9: Int = 512,
    ): Quad<LongArray, LongArray, LongArray, LongArray> {
        val b86 = LongArray(0x400 / 4)
        // 40-knot DR gain curve at 0x008..0x054
        val drWord = (drGainQ9 and 0x3FFF).toLong() or (((drGainQ9 and 0x3FFF).toLong()) shl 16)
        for (i in 0 until 20) b86[0x008 / 4 + i] = drWord
        // 3x3 CCM at 0x204..0x218
        b86[0x204 / 4 + 0] = packSigned13Pair(ccmDiag.first, 0)
        b86[0x204 / 4 + 1] = packSigned13Pair(0, 0)
        b86[0x204 / 4 + 2] = packSigned13Pair(0, ccmDiag.second)
        b86[0x204 / 4 + 3] = packSigned13Pair(0, 0)
        b86[0x204 / 4 + 4] = packSigned13Pair(0, 0)
        b86[0x204 / 4 + 5] = packSigned13Pair(ccmDiag.third, 0)
        // Linear 3x31-knot 14-bit tone curve at 0x21C..0x2E0
        b86[0x21C / 4] = 0x1111_1111L
        b86[0x21C / 4 + 1] = 0x1111_1111L
        fun writeLinearKnots(wordOffset: Int) {
            for (k in 0 until 31 step 2) {
                val v0 = ((k * 16383) / 30).coerceIn(0, 16383)
                val v1 = if (k + 1 < 31) (((k + 1) * 16383) / 30).coerceIn(0, 16383) else 0
                b86[wordOffset + k / 2] = v0.toLong() or (v1.toLong() shl 16)
            }
        }
        writeLinearKnots(0x21C / 4 + 2)
        writeLinearKnots(0x21C / 4 + 18)
        writeLinearKnots(0x21C / 4 + 34)

        val b87 = LongArray(0x400 / 4)
        b87[0x200 / 4] = ctrl87200
        // BT.601 packed 2x13b RGB -> YCbCr matrix at 0x204..0x214
        b87[0x204 / 4 + 0] = packSigned13Pair(306, 601)
        b87[0x204 / 4 + 1] = packSigned13Pair(117, -173)
        b87[0x204 / 4 + 2] = packSigned13Pair(-339, 512)
        b87[0x204 / 4 + 3] = packSigned13Pair(512, -429)
        b87[0x204 / 4 + 4] = packSigned13Pair(-83, 0)
        // 2x2 Q10 chroma matrix at 0x238..0x23C
        b87[0x238 / 4] = packSigned13Pair(chroma534.first, chroma534.second)
        b87[0x23C / 4] = packSigned13Pair(chroma538.first, chroma538.second)

        val b88 = LongArray(16)
        val b98 = LongArray(16).apply { this[0] = ctrl98000 }
        return Quad(b86, b87, b88, b98)
    }

    private data class Quad<A, B, C, D>(val a: A, val b: B, val c: C, val d: D)

    private fun evalYcbcr(cp: IspColorPipeline, r: Int, g: Int, b: Int): IntArray {
        val m = cp.yuv
        val sh = cp.yuvShift
        val y = ((m[0] * r + m[1] * g + m[2] * b) shr sh).coerceIn(0, 255)
        if (cp.monochromeMode) return intArrayOf(y, 128, 128)
        val cb = (128 + ((m[3] * r + m[4] * g + m[5] * b) shr sh)).coerceIn(0, 255)
        val cr = (128 + ((m[6] * r + m[7] * g + m[8] * b) shr sh)).coerceIn(0, 255)
        return intArrayOf(y, cb, cr)
    }

    private fun sampleChromaMagnitude(cp: IspColorPipeline, r: Int, g: Int, b: Int): Double {
        val out = evalYcbcr(cp, r, g, b)
        val dCb = out[1] - 128
        val dCr = out[2] - 128
        return kotlin.math.hypot(dCb.toDouble(), dCr.toDouble())
    }

    @Test
    fun `still ISP chroma matrix orders Velvia above Provia above Classic Chrome above Bleach Bypass and keeps color active`() {
        val emptyFallback = LongArray(IspCoreOffsets.BANK_68000_INDEX.size)

        val provia = IspColorPipeline().apply {
            val (b86, b87, b88, b98) = buildStillBanks(0x1011_5515L, 0L, 1109 to -31, 1454 to 111)
            updateFromStillIspBanks(b86, b87, b88, b98, emptyFallback)
        }
        val velvia = IspColorPipeline().apply {
            val (b86, b87, b88, b98) = buildStillBanks(0x1011_5515L, 0L, 1277 to -119, 2044 to 246)
            updateFromStillIspBanks(b86, b87, b88, b98, emptyFallback)
        }
        val classicChrome = IspColorPipeline().apply {
            val (b86, b87, b88, b98) = buildStillBanks(0x1011_5515L, 0L, 866 to -27, 996 to 69)
            updateFromStillIspBanks(b86, b87, b88, b98, emptyFallback)
        }
        // Real silicon sets isp98000[0]==1 on both NOSTALGIC Neg. and ETERNA BLEACH BYPASS while
        // keeping isp87000[0x200] bit 10 (0x400) = 1. They MUST remain color, never monochrome!
        val nostalgicNeg = IspColorPipeline().apply {
            val (b86, b87, b88, b98) = buildStillBanks(0x1011_5515L, 1L, 1255 to 191, 1544 to -43)
            updateFromStillIspBanks(b86, b87, b88, b98, emptyFallback)
        }
        val bleachBypass = IspColorPipeline().apply {
            val (b86, b87, b88, b98) = buildStillBanks(0x1211_5515L, 1L, 550 to 14, 625 to 167)
            updateFromStillIspBanks(b86, b87, b88, b98, emptyFallback)
        }

        assertFalse(provia.monochromeMode)
        assertFalse(velvia.monochromeMode)
        assertFalse(classicChrome.monochromeMode)
        assertFalse(nostalgicNeg.monochromeMode, "NOSTALGIC Neg. must stay color even when isp98000[0]==1")
        assertFalse(bleachBypass.monochromeMode, "ETERNA BLEACH BYPASS must stay color even when isp98000[0]==1")

        // Measure red-patch chroma across Film Sims
        val cVelvia = sampleChromaMagnitude(velvia, 200, 90, 90)
        val cProvia = sampleChromaMagnitude(provia, 200, 90, 90)
        val cChrome = sampleChromaMagnitude(classicChrome, 200, 90, 90)
        val cBleach = sampleChromaMagnitude(bleachBypass, 200, 90, 90)
        val cNostalgic = sampleChromaMagnitude(nostalgicNeg, 200, 90, 90)

        assertTrue(cVelvia > cProvia * 1.15, "Velvia ($cVelvia) must exceed Provia ($cProvia)")
        assertTrue(cProvia > cChrome * 1.15, "Provia ($cProvia) must exceed Classic Chrome ($cChrome)")
        assertTrue(cChrome > cBleach * 1.15, "Classic Chrome ($cChrome) must exceed Bleach Bypass ($cBleach)")
        assertTrue(cBleach > 15.0, "Bleach Bypass ($cBleach) must retain desaturated color, not pure B&W")
        assertTrue(cNostalgic > 35.0, "Nostalgic Neg. ($cNostalgic) must retain vivid color")
    }

    @Test
    fun `still ISP monochrome produces neutral ACROS grayscale and warm SEPIA tint without stale color bleed`() {
        val (b86, b87, b88, b98) = buildStillBanks(0x1011_1115L, 1L, 0 to 0, 0 to 0)

        // 1. Neutral ACROS: fallback bank68000 in mono mode with neutral 0x0200_0200 target
        val acrosFallback = LongArray(IspCoreOffsets.BANK_68000_INDEX.size).apply {
            this[IspCoreOffsets.BANK_68000_INDEX.getValue(0x010)] = 0x11L
            this[IspCoreOffsets.BANK_68000_INDEX.getValue(0xC00)] = 0x01L
            this[IspCoreOffsets.BANK_68000_INDEX.getValue(0xCA0)] = 0x0200_0200L
        }
        val acros = IspColorPipeline().apply {
            updateFromStillIspBanks(b86, b87, b88, b98, acrosFallback)
        }
        assertTrue(acros.monochromeMode, "ACROS must be neutral monochromeMode=true")
        assertEquals(0, acros.monoToneDeltaCb)
        assertEquals(0, acros.monoToneDeltaCr)

        // 2. SEPIA: fallback bank68000 in mono mode with real-silicon 0x01CC_0233 target (dCb=-52, dCr=+51)
        val sepiaFallback = LongArray(IspCoreOffsets.BANK_68000_INDEX.size).apply {
            this[IspCoreOffsets.BANK_68000_INDEX.getValue(0x010)] = 0x11L
            this[IspCoreOffsets.BANK_68000_INDEX.getValue(0xC00)] = 0x01L
            this[IspCoreOffsets.BANK_68000_INDEX.getValue(0xCA0)] = 0x01CC_0233L
        }
        val sepia = IspColorPipeline().apply {
            updateFromStillIspBanks(b86, b87, b88, b98, sepiaFallback)
        }
        assertFalse(sepia.monochromeMode, "SEPIA must disable zero-chroma bypass so warm tint emits")
        assertEquals(-52, sepia.monoToneDeltaCb)
        assertEquals(51, sepia.monoToneDeltaCr)
        val grayOut = evalYcbcr(sepia, 160, 160, 160)
        assertTrue(grayOut[1] < 118, "SEPIA mid-gray must shift Cb cooler/yellow (got ${grayOut[1]})")
        assertTrue(grayOut[2] > 138, "SEPIA mid-gray must shift Cr warmer/red (got ${grayOut[2]})")
        // Pure black stays neutral (Cb=128, Cr=128)
        val blackOut = evalYcbcr(sepia, 0, 0, 0)
        assertTrue(abs(blackOut[1] - 128) <= 1 && abs(blackOut[2] - 128) <= 1, "SEPIA black must stay neutral")

        // 3. Offline RAW conversion guard: if fallback bank68000 is in COLOR mode (0x010 bit4==0),
        //    stale 0xCA0 must NOT bleed into Still monochrome ACROS!
        val staleColorFallback = LongArray(IspCoreOffsets.BANK_68000_INDEX.size).apply {
            this[IspCoreOffsets.BANK_68000_INDEX.getValue(0x010)] = 0x00L
            this[IspCoreOffsets.BANK_68000_INDEX.getValue(0xC00)] = 0x01L
            this[IspCoreOffsets.BANK_68000_INDEX.getValue(0xCA0)] = 0x01CC_0233L
        }
        val offlineAcros = IspColorPipeline().apply {
            updateFromStillIspBanks(b86, b87, b88, b98, staleColorFallback)
        }
        assertTrue(offlineAcros.monochromeMode, "Stale color LiveView bank68000 must not tint Still ACROS")
    }
}
