package com.github.nyabanban.fuji.emulator.api

import org.junit.jupiter.api.Test
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

class Imx461ExposureLatchTest {

    private class FakeExposurePort(
        override var hasExposureRegs: Boolean = true,
        override var shr15: Int = 0,
        override var svr12: Int = 0,
        override var pgc12: Int = 2066,
        override var pgcSecondary12: Int = 2066,
        override var hcgEnabled: Boolean = false,
        override var vmax12: Int = 0,
        override var dgain8: Int = 0,
        override var mdsel8: Int = 0,
        override var modeFlags04: Int = 0,
        override var movieShr15: Int = 0,
        var movieFrameRows: Int = 0,
        var regholdActive: Boolean = false,
        private val latch: Imx461ExposureLatch = Imx461ExposureLatch(),
    ) : Imx461ExposurePort {
        fun commit(
            shr: Int = shr15,
            svr: Int = svr12,
            vmax: Int = vmax12,
            pgc: Int = pgc12,
            hcg: Boolean = hcgEnabled,
            reghold: Boolean = regholdActive,
            mdsel: Int = mdsel8,
            flags04: Int = modeFlags04,
            movieShr: Int = movieShr15,
            movieFrameRows: Int = this.movieFrameRows,
        ) {
            shr15 = shr
            svr12 = svr
            vmax12 = vmax
            pgc12 = pgc
            hcgEnabled = hcg
            regholdActive = reghold
            mdsel8 = mdsel
            modeFlags04 = flags04
            movieShr15 = movieShr
            this.movieFrameRows = movieFrameRows
            latch.observe(shr15, svr12, vmax12, pgc12, hcgEnabled, regholdActive, mdsel8, modeFlags04, movieShr15, this.movieFrameRows)
        }

        override val effectiveExposureState: Imx461ExposureState
            get() = latch.resolveState(shr15, svr12, vmax12, pgc12, hcgEnabled, regholdActive, mdsel8, modeFlags04, movieShr15, movieFrameRows)
    }

    @Test
    fun framePeriodAndInFrameBoundaryChecksHandleImplicitAndExplicitVmax() {
        assertEquals(905L, Imx461ExposurePort.framePeriodUnits(svr12 = 0, vmax12 = 0))
        assertEquals(2715L, Imx461ExposurePort.framePeriodUnits(svr12 = 2, vmax12 = 0))
        assertEquals(6000L, Imx461ExposurePort.framePeriodUnits(svr12 = 2, vmax12 = 2000))

        assertTrue(Imx461ExposurePort.isShutterWithinFrame(shr15 = 727, svr12 = 0, vmax12 = 0))
        assertTrue(Imx461ExposurePort.isShutterWithinFrame(shr15 = 900, svr12 = 0, vmax12 = 0)) // 1/4000 s
        assertTrue(Imx461ExposurePort.isShutterWithinFrame(shr15 = 904, svr12 = 0, vmax12 = 0))
        assertFalse(Imx461ExposurePort.isShutterWithinFrame(shr15 = 905, svr12 = 0, vmax12 = 0))
        assertFalse(Imx461ExposurePort.isShutterWithinFrame(shr15 = 1705, svr12 = 0, vmax12 = 0))
        assertTrue(Imx461ExposurePort.isShutterWithinFrame(shr15 = 1705, svr12 = 1, vmax12 = 0)) // 2-frame SVR long exposure
        assertTrue(Imx461ExposurePort.isShutterWithinFrame(shr15 = 1705, svr12 = 0, vmax12 = 2000))
        assertFalse(Imx461ExposurePort.isShutterWithinFrame(shr15 = 2000, svr12 = 0, vmax12 = 2000))
    }

    @Test
    fun outOfFrameModeReloadWriteHoldsLastValidTimingWhileLegitimateShutterSpeedsPassThrough() {
        val latch = Imx461ExposureLatch()
        val port = FakeExposurePort(latch = latch)

        // Normal 1/100 s LiveView AE timing (SHR=727, SVR=0, VMAX=0 -> intUnits=178)
        port.commit(shr = 727, svr = 0, vmax = 0)
        val before = Imx461ExposurePort.computeEffectiveExposure(port)
        assertEquals(Imx461ShutterTiming(727, 0, 0), port.effectiveShutterTiming)
        assertEquals(2543L, before.durationNanos)

        // Film Simulation switch mode-reload writes SHR=1705 with SVR=0, VMAX=0 (out of implicit 905 frame)
        port.commit(shr = 1705, svr = 0, vmax = 0)
        assertEquals(1705, port.shr15) // raw SPI register stays faithful
        assertEquals(Imx461ShutterTiming(727, 0, 0), port.effectiveShutterTiming)
        assertEquals(1L, latch.heldOutOfFrameCount)
        assertEquals(before, Imx461ExposurePort.computeEffectiveExposure(port))

        // Genuine 1/4000 s manual shutter (SHR=900, in-frame) updates immediately
        port.commit(shr = 900, svr = 0, vmax = 0)
        assertEquals(Imx461ShutterTiming(900, 0, 0), port.effectiveShutterTiming)
        val fast = Imx461ExposurePort.computeEffectiveExposure(port)
        assertTrue(fast.durationNanos < 100L, "1/4000 s manual shutter must pass through (got ${fast.durationNanos})")

        // Genuine multi-frame long exposure (SVR=4, SHR=1705 < 5*905=4525) updates immediately
        port.commit(shr = 1705, svr = 4, vmax = 0)
        assertEquals(Imx461ShutterTiming(1705, 4, 0), port.effectiveShutterTiming)
        val longExp = Imx461ExposurePort.computeEffectiveExposure(port)
        assertTrue(longExp.durationNanos > before.durationNanos * 5, "Multi-frame SVR long exposure must pass through (got ${longExp.durationNanos})")
    }

    @Test
    fun snapshotRoundTripAndValidation() {
        val latch = Imx461ExposureLatch()
        assertNull(latch.snapshot())
        latch.observe(727, 0, 0)
        latch.observe(1705, 0, 0)
        val snap = assertNotNull(latch.snapshot())

        val restored = Imx461ExposureLatch()
        restored.restore(snap)
        assertEquals(Imx461ShutterTiming(727, 0, 0), restored.latched)
        assertEquals(1L, restored.heldOutOfFrameCount)
        assertEquals(Imx461ShutterTiming(727, 0, 0), restored.resolve(1705, 0, 0))

        assertFailsWith<IllegalArgumentException> {
            Imx461ExposureLatch().restore(
                mapOf("shr15" to 1705L, "svr12" to 0L, "vmax12" to 0L, "heldOutOfFrameCount" to 0L),
            )
        }
    }

    @Test
    fun hcgGainStepMatchesLiveImx461DualNativeTransitionWithoutBrightnessCliffAndRespectsReghold() {
        val latch = Imx461ExposureLatch()
        val port = FakeExposurePort(latch = latch)

        // Live GFX100S 2.13 AE transition across HCG=1 -> HCG=0 (smooth 0.660x/step = -0.60 EV):
        //   PGC=3323 (HCG=1) -> PGC=2925 (HCG=1) -> PGC=2322 (HCG=1) -> PGC=3199 (HCG=0) -> PGC=2747 (HCG=0)
        port.commit(shr = 727, pgc = 2925, hcg = true)
        val isoBeforeHcg = Imx461ExposurePort.computeEffectiveExposure(port).iso
        port.commit(shr = 727, pgc = 2322, hcg = true)
        val isoAtHcg1 = Imx461ExposurePort.computeEffectiveExposure(port).iso
        port.commit(shr = 727, pgc = 3199, hcg = false)
        val isoAtHcg0 = Imx461ExposurePort.computeEffectiveExposure(port).iso
        port.commit(shr = 727, pgc = 2747, hcg = false)
        val isoAfterHcg0 = Imx461ExposurePort.computeEffectiveExposure(port).iso

        val stepInHcg1 = isoAtHcg1.toDouble() / isoBeforeHcg.toDouble()
        val stepAcrossHcg = isoAtHcg0.toDouble() / isoAtHcg1.toDouble()
        val stepInHcg0 = isoAfterHcg0.toDouble() / isoAtHcg0.toDouble()
        assertTrue(stepInHcg1 in 0.64..0.68, "Expected ~0.66x step inside HCG=1, got $stepInHcg1")
        assertTrue(stepAcrossHcg in 0.64..0.68, "Expected smooth ~0.66x step across HCG 1->0 without cliff, got $stepAcrossHcg")
        assertTrue(stepInHcg0 in 0.64..0.69, "Expected ~0.665x step inside HCG=0, got $stepInHcg0")

        // Atomic REGHOLD protection: toggling HCG=1 BEFORE resetting PGC=2322 (or SVR=1 before SHR)
        // must NOT leak a +1.6..+2 EV bright spike while REGHOLD is asserted.
        val steady = Imx461ExposurePort.computeEffectiveExposure(port)
        port.commit(shr = 727, svr = 1, pgc = 2747, hcg = true, reghold = true)
        assertEquals(steady, Imx461ExposurePort.computeEffectiveExposure(port))
        // Clearing REGHOLD commits the final paired (SVR=0, SHR=727, PGC=2322, HCG=1) cleanly
        port.commit(shr = 727, svr = 0, pgc = 2322, hcg = true, reghold = false)
        assertEquals(isoAtHcg1, Imx461ExposurePort.computeEffectiveExposure(port).iso)
    }

    @Test
    fun movieModeUsesPrimaryShr1AndSvr1AgainstModeFramePeriodWhileIgnoringSecondaryShr2() {
        val latch = Imx461ExposureLatch()
        val port = FakeExposurePort(latch = latch)

        // Live GFX100S 2.13 FHD 59.94p Movie mode (MDSEL=0x92, r04=0x07, period=644 ticks, 155 ticks = 1/250 s):
        // Firmware drives primary Movie shutter via SHR1 (0x0016/17) + SVR1 (0x0012/13), while
        // secondary SHR2 (0x0023/24) runs ~4 EV shorter (e.g. 620..641) and must not hijack exposure.
        port.commit(shr = 2, svr = 0, vmax = 0, pgc = 2066, hcg = false, mdsel = 0x92, flags04 = 0x07, movieShr = 620)
        val expAt60 = Imx461ExposurePort.computeEffectiveExposure(port)
        // 1/60 s -> SHR1=2 -> intUnits = 644 - 2 = 642 -> (642 / 155) * 1000 = 4142 ns
        assertEquals(4142L, expAt60.durationNanos)
        assertEquals(100, expAt60.iso)

        // Turning shutter from 1/60 s to 1/125 s (SHR1=337, SHR2 still 620) halves integration cleanly
        port.commit(shr = 337, svr = 0, vmax = 0, pgc = 2066, hcg = false, mdsel = 0x92, flags04 = 0x07, movieShr = 620)
        val expAt125 = Imx461ExposurePort.computeEffectiveExposure(port)
        // 1/125 s -> SHR1=337 -> intUnits = 644 - 337 = 307 -> (307 / 155) * 1000 = 1981 ns
        assertEquals(1981L, expAt125.durationNanos)
        assertTrue(expAt125.durationNanos < expAt60.durationNanos / 2)

        // Bright Movie Auto shutter (SHR1=495 -> 149 ticks = 961 ns, SHR2 pinned at 641)
        port.commit(shr = 495, svr = 0, vmax = 0, pgc = 2066, hcg = false, mdsel = 0x92, flags04 = 0x07, movieShr = 641)
        val expAt495 = Imx461ExposurePort.computeEffectiveExposure(port)
        assertEquals(961L, expAt495.durationNanos)

        // Out-of-frame Movie SHR1 (>= 644 with SVR1=0, e.g. stale Still SHR=740 during STILL->MOVIE transition) holds last valid state
        port.commit(shr = 740, svr = 0, vmax = 0, pgc = 2066, hcg = false, mdsel = 0x92, flags04 = 0x07, movieShr = 641)
        assertEquals(expAt495, Imx461ExposurePort.computeEffectiveExposure(port))
        assertEquals(1L, latch.heldOutOfFrameCount)

        // Snapshot round-trip preserves Movie-mode fields
        val snap = assertNotNull(latch.snapshot())
        val restored = Imx461ExposureLatch()
        restored.restore(snap)
        assertEquals(Imx461ExposureState(495, 0, 0, 2066, false, 0x92, 0x07, 641), restored.latchedState)

        // 4K 29.97p Movie mode (MDSEL=0x91, period=1291 ticks, 155 ticks = 1/250 s)
        port.commit(shr = 1136, svr = 0, vmax = 0, pgc = 2066, hcg = false, mdsel = 0x91, flags04 = 0x03, movieShr = 1280)
        assertEquals(1000L, Imx461ExposurePort.computeEffectiveExposure(port).durationNanos)

        // FHD 50p PAL Movie mode (MDSEL=0x92, r04=0x03, period=772 ticks)
        port.commit(shr = 617, svr = 0, vmax = 0, pgc = 2066, hcg = false, mdsel = 0x92, flags04 = 0x03, movieShr = 760)
        assertEquals(1000L, Imx461ExposurePort.computeEffectiveExposure(port).durationNanos)
    }
    @Test
    fun movieTimingUsesTheCcdtgFramePeriodAtSlowRecordingRates() {
        for ((mode, rows) in listOf(0x92 to 1288, 0x92 to 644, 0x91 to 1291, 0x91 to 1548)) {
            val latch = Imx461ExposureLatch()
            latch.observe(rows - 6, 0, 0, mdsel8 = mode, modeFlags04 = 3, movieShr15 = rows - 3, movieFrameRows = rows)
            val state = assertNotNull(latch.latchedState)
            assertEquals(rows, state.movieFrameRows)
            val port = object : Imx461ExposurePort by FakeExposurePort() {
                override val hasExposureRegs = true
                override val effectiveExposureState = state
            }
            assertEquals(39L, Imx461ExposurePort.computeEffectiveExposure(port).durationNanos)
            latch.observe(rows, 0, 0, mdsel8 = mode, modeFlags04 = 3, movieShr15 = rows - 3, movieFrameRows = rows)
            assertEquals(state, latch.latchedState)
            assertEquals(state, Imx461ExposureLatch().apply { restore(latch.snapshot()) }.latchedState)
        }
    }

    @Test
    fun movieIntegrationMustFinishBeforeAnExtendedReadoutBecomesVisible() {
        var tick = 100L
        val clock = EmulationClock { tick }
        val latch = Imx461ExposureLatch(clock)
        fun program(shutter: Int, frames: Int, gain: Int = 2260) =
            latch.observe(shutter, frames, 0, gain, true, false, 0x91, 3, 1285, 1291)
        fun output(source: Imx461ExposureLatch) =
            source.resolveState(1200, 4, 0, 2600, true, false, 0x91, 3, 1285, 1291)

        program(1280, 0)
        program(1200, 4)
        val deadline = tick + ((5 * 1291L - 1200) * 54_000_000L + 38_649) / 38_650
        tick += 1_801_800
        assertEquals(1280, output(latch).shr15)
        program(1200, 4, 2600)
        val restored = Imx461ExposureLatch(clock).apply { restore(latch.snapshot()) }
        program(1277, 0)
        val shortDeadline = tick + ((1291L - 1277) * 54_000_000L + 38_649) / 38_650
        tick = shortDeadline - 1
        assertEquals(1280, latch.resolveState(1277, 0, 0, 2260, true, false, 0x91, 3, 1285, 1291).shr15)
        tick++
        assertEquals(1277, latch.resolveState(1277, 0, 0, 2260, true, false, 0x91, 3, 1285, 1291).shr15)
        tick = deadline - 1
        assertEquals(1280, output(restored).shr15)
        tick++
        assertEquals(1200, output(restored).shr15)
        assertEquals(2600, output(restored).pgc12)
    }

    @Test
    fun fhd5994ReadoutWaitsForTheSingleFrameShutterProgramWhenDmaRunsMidIntegration() {
        var tick = 2_030_866_658L
        val latch = Imx461ExposureLatch(EmulationClock { tick })
        fun program(shutter: Int) = latch.observe(shutter, 0, 0, 3318, true, false, 0x92, 7, 641, 644)
        fun read() = latch.resolveState(244, 0, 0, 3318, true, false, 0x92, 7, 641, 644).shr15
        program(596)
        program(244)
        tick = 2_030_897_324L
        assertEquals(596, read())
        val readyAt = 2_030_866_658L + (400 * 54_000_000L + 38_649) / 38_650
        tick = readyAt - 1
        assertEquals(596, read())
        tick++
        assertEquals(244, read())
    }

    @Test
    fun rapidMovieAeShutterUpdatesNeverStarveReadoutDeadline() {
        var tick = 1_000_000L
        val latch = Imx461ExposureLatch(EmulationClock { tick })
        fun program(shutter: Int) = latch.observe(shutter, 0, 0, 2066, false, false, 0x92, 7, 641, 644)

        // Start overexposed (SHR1=100 -> 544 rows integration -> ~760,052 ticks delay)
        program(100)
        val firstUpdateTick = tick
        program(180) // 464 rows -> ~648,280 ticks deadline
        val firstDeadline = firstUpdateTick + ((644L - 180L) * 54_000_000L + 38_649L) / 38_650L

        // Continuous AE stepping faster than the readout delay must NEVER push readoutReadyAt out forever.
        for (shr in listOf(260, 340, 420, 500)) {
            tick += 150_000L
            program(shr)
        }
        // By firstDeadline, the latest AE shutter MUST be visible (not starved at stale SHR1=100).
        tick = firstDeadline
        assertEquals(500, latch.resolveState(500, 0, 0, 2066, false, false, 0x92, 7, 641, 644).shr15)
    }

    @Test
    fun movieGainUpdateBeforePairedShr1NeverExposesOrFreezesBrightWhiteFlashTransient() {
        var tick = 5_000_000L
        val latch = Imx461ExposureLatch(EmulationClock { tick })

        // Steady state: long shutter (SHR1=244) with low ISO (PGC=2066, HCG=false)
        latch.observe(244, 0, 0, 2066, false, false, 0x92, 7, 641, 644)
        // Burst 1: firmware raises ISO (PGC=3300, HCG=true) BEFORE shortening SHR1 -> would be +3 EV white flash
        tick += 10_000L
        latch.observe(244, 0, 0, 3300, true, false, 0x92, 7, 641, 644)
        val midSplit = latch.resolveState(244, 0, 0, 3300, true, false, 0x92, 7, 641, 644)
        assertEquals(2066, midSplit.pgc12, "Split PGC/HCG update must not immediately expose bright transient")
        assertFalse(midSplit.hcgEnabled)

        // Burst 2: paired SHR1=600 arrives shortly after; previousReadout must remain clean pre-split state
        tick += 1_000L
        latch.observe(600, 0, 0, 3300, true, false, 0x92, 7, 641, 644)
        val duringShort = latch.resolveState(600, 0, 0, 3300, true, false, 0x92, 7, 641, 644)
        assertEquals(244, duringShort.shr15)
        assertEquals(2066, duringShort.pgc12, "Paired SHR1 must not freeze split bright PGC/HCG into previousReadout")
        assertFalse(duringShort.hcgEnabled)

        // After short integration finishes, paired (SHR1=600, PGC=3300, HCG=true) becomes visible cleanly
        tick += ((644L - 600L) * 54_000_000L + 38_649L) / 38_650L
        val settled = latch.resolveState(600, 0, 0, 3300, true, false, 0x92, 7, 641, 644)
        assertEquals(600, settled.shr15)
        assertEquals(3300, settled.pgc12)
        assertTrue(settled.hcgEnabled)

        // Pure gain-only change (manual ISO dial with no following SHR1) still settles within <= 1 frame
        tick += 1_000L
        latch.observe(600, 0, 0, 2470, false, false, 0x92, 7, 641, 644)
        assertEquals(3300, latch.resolveState(600, 0, 0, 2470, false, false, 0x92, 7, 641, 644).pgc12)
        tick += 1_000_000L
        assertEquals(2470, latch.resolveState(600, 0, 0, 2470, false, false, 0x92, 7, 641, 644).pgc12)
    }

    @Test
    fun computeEffectiveStillExposureDecodesMechanicalEfcsAndElectronicShuttersAcrossBitDepths() {
        fun portWith(timing: StillShutterHardwareTiming?) = object : Imx461ExposurePort {
            override val hasExposureRegs = true
            override val shr15 = timing?.shr15 ?: 0
            override val svr12 = timing?.svr12 ?: 0
            override val pgc12 = timing?.pgc12 ?: 2066
            override val pgcSecondary12 = pgc12
            override val hcgEnabled = timing?.hcgEnabled ?: false
            override val vmax12 = 0
            override val dgain8 = 0
            override val mdsel8 = timing?.mdsel8 ?: 0x40
            override val stillShutterTiming = timing
        }

        // Original firmware lengths when front and rear pulses are armed at different times.
        for ((front, tv16, duration) in listOf(
            Triple(1_627_468L, 101, 3145L), Triple(743_429L, 69, 12582L),
            Triple(738_866L, 16, 125000L), Triple(756_104L, 0, 250000L),
        )) {
            val port = portWith(StillShutterHardwareTiming(0x40, 3, 0, 706, false, 8900, 720_614L, front))
            assertEquals(1L, Imx461ExposurePort.computeEffectiveStillExposure(port)?.durationNanos)
            assertEquals(duration, Imx461ExposurePort.computeEffectiveStillExposure(port, 1000L, 100, tv16)?.durationNanos)
        }
        val validPulses = portWith(StillShutterHardwareTiming(0x40, 3, 0, 706, false, 8900, 449_200L, 2702L))
        assertEquals(1550L, Imx461ExposurePort.computeEffectiveStillExposure(validPulses, 1000L, 100, 0)?.durationNanos)

        // 1. Mechanical Shutter (MS): 14-bit 0x40 at 1/640 s, 1/160 s, 1/40 s (72 MHz TGCLK ticks)
        val ms640 = assertNotNull(
            Imx461ExposurePort.computeEffectiveStillExposure(
                portWith(StillShutterHardwareTiming(0x40, shr15 = 2, svr12 = 0, pgc12 = 2066, hcgEnabled = false, frameLines = 8900, rearCurtainDelayTicks = 212_500L, frontCurtainDelayTicks = 100_000L)),
            ),
        )
        val ms160 = assertNotNull(
            Imx461ExposurePort.computeEffectiveStillExposure(
                portWith(StillShutterHardwareTiming(0x40, shr15 = 2, svr12 = 0, pgc12 = 2066, hcgEnabled = false, frameLines = 8900, rearCurtainDelayTicks = 550_000L, frontCurtainDelayTicks = 100_000L)),
            ),
        )
        val ms40 = assertNotNull(
            Imx461ExposurePort.computeEffectiveStillExposure(
                portWith(StillShutterHardwareTiming(0x40, shr15 = 2, svr12 = 0, pgc12 = 2066, hcgEnabled = false, frameLines = 8900, rearCurtainDelayTicks = 1_900_000L, frontCurtainDelayTicks = 100_000L)),
            ),
        )
        assertEquals(391L, ms640.durationNanos)
        assertEquals(1563L, ms160.durationNanos)
        assertEquals(6250L, ms40.durationNanos)
        assertEquals(100, ms640.iso)

        // MS 16-bit (0x00) multi-frame long exposure with HCG ISO boost
        val msLong = assertNotNull(
            Imx461ExposurePort.computeEffectiveStillExposure(
                portWith(StillShutterHardwareTiming(0x00, shr15 = 2, svr12 = 1, pgc12 = 2066, hcgEnabled = true, frameLines = 8900, rearCurtainDelayTicks = 500_000L, frontCurtainDelayTicks = 100_000L)),
            ),
        )
        assertTrue(msLong.durationNanos > 90_000L, "Multi-frame 16-bit MS exposure should include SVR*frameLines*hmax")
        assertEquals(300, msLong.iso)

        // 2. EFCS: Rear curtain only (bank 0) + electronic front curtain SHR=146 (~5.5 ms) + EEPROM -4.528 ms travel comp
        val frontTicks = 146L * 2L * 1352L // 394,784 ticks
        val efcs160Rear = frontTicks + 450_000L - Imx461ExposurePort.EFCS_REAR_CURTAIN_TRAVEL_TICKS
        val efcs160 = assertNotNull(
            Imx461ExposurePort.computeEffectiveStillExposure(
                portWith(StillShutterHardwareTiming(0x40, shr15 = 146, svr12 = 0, pgc12 = 2470, hcgEnabled = false, frameLines = 8900, rearCurtainDelayTicks = efcs160Rear, frontCurtainDelayTicks = null)),
            ),
        )
        assertEquals(1563L, efcs160.durationNanos)
        assertEquals(125, efcs160.iso)

        // 3. Electronic Shutter (ES): 12-bit 0x80 (hmax=930) at 1/160 s -> intLines=484 -> SHR=(8900-484)/2=4208
        val es160 = assertNotNull(
            Imx461ExposurePort.computeEffectiveStillExposure(
                portWith(StillShutterHardwareTiming(0x80, shr15 = 4208, svr12 = 0, pgc12 = 2066, hcgEnabled = false, frameLines = 8900)),
            ),
        )
        assertEquals(1563L, es160.durationNanos)

        // Dummy MS constant SHR=2 with SVR=0 and no armed curtain banks must return null (fallback to LV latch)
        assertNull(
            Imx461ExposurePort.computeEffectiveStillExposure(
                portWith(StillShutterHardwareTiming(0x40, shr15 = 2, svr12 = 0, pgc12 = 2066, hcgEnabled = false, frameLines = 8900)),
            ),
        )
    }

    @Test
    fun evfBoostFpsPriorityModeMdsel0xAfUses1052UnitPeriodAnd90kHzLineClock() {
        val latch = Imx461ExposureLatch()
        val port = FakeExposurePort(latch = latch)

        // Live GFX100S 2.13 BOOST -> EVF FRAME RATE PRIORITY (T[9], MDSEL=0xAF, 85.766 fps, v1=1052, h=798):
        // SHR in 905..1051 must be accepted as in-frame (NOT frozen by the 60 fps 905-unit cap).
        assertTrue(Imx461ExposurePort.isShutterWithinFrame(shr15 = 1026, svr12 = 0, vmax12 = 0, mdsel8 = 0xAF))
        assertFalse(Imx461ExposurePort.isShutterWithinFrame(shr15 = 1052, svr12 = 0, vmax12 = 0, mdsel8 = 0xAF))

        // Nominal 1/250 s integration (~361 units -> SHR = 1052 - 361 = 691) maps to ~1000 ns (not 5x overexposed).
        port.commit(shr = 691, svr = 0, vmax = 0, pgc = 2066, hcg = false, mdsel = 0xAF, flags04 = 0x02)
        val nom = Imx461ExposurePort.computeEffectiveExposure(port)
        assertEquals(1000L, nom.durationNanos)
        assertEquals(100, nom.iso)

        // Shorter shutter SHR=980 (int=72 units) darkens proportionally and is latched cleanly.
        port.commit(shr = 980, svr = 0, vmax = 0, pgc = 2066, hcg = false, mdsel = 0xAF, flags04 = 0x02)
        val fast = Imx461ExposurePort.computeEffectiveExposure(port)
        assertEquals(199L, fast.durationNanos)
        assertEquals(980, latch.latchedState?.shr15)
        assertEquals(0L, latch.heldOutOfFrameCount)
    }

    @Test
    fun movieAfSweepReturnFrom0xB1DoesNotFreezeCrossModeWhiteFlash() {
        var tick = 10_000_000L
        val latch = Imx461ExposureLatch(EmulationClock { tick })

        // 1. Movie Preview 4:3 PDAF AF-S sweep (MDSEL=0xB1, 905 rows); firmware writes Movie SHR1=450 first
        latch.observe(shr15 = 830, svr12 = 0, vmax12 = 0, pgc12 = 2200, hcgEnabled = true, mdsel8 = 0xB1)
        tick += 5_000L
        latch.observe(shr15 = 450, svr12 = 0, vmax12 = 0, pgc12 = 2200, hcgEnabled = true, mdsel8 = 0xB1)
        // 2. Microseconds later firmware commits MDSEL=0x92 (first with stale 905 CCDTG rows, then shrunk to 644 rows)
        tick += 200L
        latch.observe(shr15 = 450, svr12 = 0, vmax12 = 0, pgc12 = 2200, hcgEnabled = true, mdsel8 = 0x92, modeFlags04 = 0x07, movieShr15 = 641, movieFrameRows = 905)
        val afterMdselSwitch = latch.resolveState(450, 0, 0, 2200, true, false, 0x92, 0x07, 641, 905)
        assertEquals(0x92, afterMdselSwitch.mdsel8, "Cross-mode 0xB1 -> 0x92 reload must not freeze stale 0xB1 readout")

        tick += 200L
        latch.observe(shr15 = 450, svr12 = 0, vmax12 = 0, pgc12 = 2200, hcgEnabled = true, mdsel8 = 0x92, modeFlags04 = 0x07, movieShr15 = 641, movieFrameRows = 644)
        val afterCcdtgShrink = latch.resolveState(450, 0, 0, 2200, true, false, 0x92, 0x07, 641, 644)
        assertEquals(644, afterCcdtgShrink.movieFrameRows, "Shrinking CCDTG rows 905 -> 644 must apply immediately without 16.6ms white flash")
    }

    @Test
    fun stillLiveViewAfExtendedCcdtgFrameRowsPreventsDarkeningAndHoldsReleaseTemplateReset() {
        val latch = Imx461ExposureLatch()
        val port = FakeExposurePort(latch = latch)

        // 1. Standard 60fps Still LiveView (MDSEL=0xB1, CCDTG=0x2FFDC sentinel -> frameRows=0 -> 905 rows):
        //    SHR=453 -> int=452 rows -> dur = round(452/70 * 1000) = 6457 ns.
        port.commit(shr = 453, svr = 0, vmax = 0, pgc = 3350, hcg = false, mdsel = 0xB1, flags04 = 0x02, movieFrameRows = 0)
        val beforeAf = Imx461ExposurePort.computeEffectiveExposure(port)
        assertEquals(6457L, beforeAf.durationNanos)

        // 2. Low-light Still AF (T[23], MDSEL=0xB1, CCDTG=0x20E18 -> 1804 rows = 30fps at same 54.1kHz line clock):
        //    SHR=395 -> int=1804-395=1409 rows -> dur = round(1409/70 * 1000) = 20129 ns (NOT 510 rows / 7286 ns!).
        assertTrue(Imx461ExposurePort.isShutterWithinFrame(shr15 = 1200, svr12 = 0, vmax12 = 0, mdsel8 = 0xB1, movieFrameRows = 1804))
        assertFalse(Imx461ExposurePort.isShutterWithinFrame(shr15 = 1705, svr12 = 0, vmax12 = 0, mdsel8 = 0xB1, movieFrameRows = 0))
        port.commit(shr = 395, svr = 0, vmax = 0, pgc = 3423, hcg = false, mdsel = 0xB1, flags04 = 0x03, movieFrameRows = 1804)
        val duringAf = Imx461ExposurePort.computeEffectiveExposure(port)
        assertEquals(20129L, duringAf.durationNanos)

        // 3. Bright Still AF (CCDTG=0x206BE -> 863 rows, SHR=4 -> int=859 rows -> dur=12271 ns).
        port.commit(shr = 4, svr = 0, vmax = 0, pgc = 1363, hcg = false, mdsel = 0xB1, flags04 = 0x03, movieFrameRows = 863)
        val brightAf = Imx461ExposurePort.computeEffectiveExposure(port)
        assertEquals(12271L, brightAf.durationNanos)

        // 4. AF release 1-frame 255-reg mode-table reload template tuples (PGC=0/SHR=2, PGC=36/SHR=276,
        //    PGC=36/SHR=4 with HCG=false) must hold previous latched exposure instead of flashing black/white!
        val heldBefore = latch.heldOutOfFrameCount
        port.commit(shr = 2, svr = 0, vmax = 0, pgc = 0, hcg = false, mdsel = 0xB1, flags04 = 0x03, movieFrameRows = 902)
        port.commit(shr = 276, svr = 0, vmax = 0, pgc = 36, hcg = false, mdsel = 0xB1, flags04 = 0x03, movieFrameRows = 902)
        port.commit(shr = 4, svr = 0, vmax = 0, pgc = 36, hcg = false, mdsel = 0xB1, flags04 = 0x02, movieFrameRows = 0)
        assertEquals(heldBefore + 3L, latch.heldOutOfFrameCount)
        assertEquals(1363, port.effectiveExposureState.pgc12)
        assertEquals(863, port.effectiveExposureState.movieFrameRows)

        // 5. Genuine AE restore on next frame (PGC >= 700, e.g. ISO 50 L = 700 or ISO 100 = 2066) commits cleanly.
        port.commit(shr = 453, svr = 0, vmax = 0, pgc = 3350, hcg = false, mdsel = 0xB1, flags04 = 0x02, movieFrameRows = 0)
        assertEquals(6457L, Imx461ExposurePort.computeEffectiveExposure(port).durationNanos)
        assertEquals(0, port.effectiveExposureState.movieFrameRows)

        // 6. BOOST 85fps EVF (MDSEL=0xAF) ignores frameRows and preserves 1052-unit period / 361.0 nominal.
        assertEquals(1052L, Imx461ExposurePort.liveViewBaseFramePeriodUnits(0xAF, 1804))
    }

    @Test
    fun realSiliconDualChannelDgainShiftScalesIsoAbove6400AndRoundTripsSnapshots() {
        val latch = Imx461ExposureLatch()
        // ISO 6400 analog baseline on IMX461 HCG=1: sub = (203000 * 3) / 6400 = 95 -> PGC = 4001
        latch.observe(shr15 = 727, svr12 = 0, vmax12 = 0, pgc12 = 4001, hcgEnabled = true, dgainShift = 0)
        val basePort = object : Imx461ExposurePort by FakeExposurePort() {
            override val hasExposureRegs = true
            override val effectiveExposureState get() = latch.latchedState!!
        }
        val iso6400 = Imx461ExposurePort.computeEffectiveExposure(basePort).iso
        assertTrue(iso6400 in 6000..6800, "Expected ~ISO 6400 at PGC=4001 HCG=1 dgain=0, got $iso6400")

        // dgainShift=1..3 (0x003A/0x003C = 1..3) doubles ISO cleanly up to 51200
        latch.observe(shr15 = 727, svr12 = 0, vmax12 = 0, pgc12 = 4001, hcgEnabled = true, dgainShift = 1)
        val iso12800 = Imx461ExposurePort.computeEffectiveExposure(basePort).iso
        assertTrue(iso12800 in 12000..13600, "Expected ~ISO 12800 at dgainShift=1, got $iso12800")

        latch.observe(shr15 = 727, svr12 = 0, vmax12 = 0, pgc12 = 4001, hcgEnabled = true, dgainShift = 3)
        val iso51200 = Imx461ExposurePort.computeEffectiveExposure(basePort).iso
        assertEquals(51_200, iso51200, "Expected ISO 51200 cap at dgainShift=3, got $iso51200")

        // Snapshot round-trip preserves dgainShift and still restores legacy snapshots without dgainShift
        val snap = assertNotNull(latch.snapshot())
        assertEquals(3L, snap["dgainShift"])
        val restored = Imx461ExposureLatch().apply { restore(snap) }
        assertEquals(3, restored.latchedState?.dgainShift)
        val legacySnap = snap.filterKeys { it != "dgainShift" }
        val restoredLegacy = Imx461ExposureLatch().apply { restore(legacySnap) }
        assertEquals(0, restoredLegacy.latchedState?.dgainShift)
    }
}
