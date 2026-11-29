package com.github.nyabanban.fuji.emulator.desktop

import com.github.nyabanban.fuji.emulator.api.DisplayPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.api.Imx461ExposurePort
import com.github.nyabanban.fuji.emulator.api.IspColorStatePort
import com.github.nyabanban.fuji.emulator.api.MmioDevice
import com.github.nyabanban.fuji.emulator.runtime.Formats
import org.junit.jupiter.api.Assumptions.assumeTrue
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.StandardCopyOption
import kotlin.math.ceil
import kotlin.test.assertEquals
import kotlin.test.assertTrue

/**
 * Env-gated (`FUJI_RUN_AF_DARK_PERF_LIVE=1`) live unmodified GFX100S 2.13 (`GXUP0004.DAT`)
 * diagnostic & verification harness for:
 * 1. Still AF darkening (`AF-S` & `AF-C` before/during/after `afOn`/`shutterHalf`) across
 *    `scene://mona-lisa` and `scene://milk-frog`, logging LCD center mean luma + IMX461 registers,
 *    CCDTG `0x194`/`0x024`, `Imx461ExposureLatch`, `ExposureParams`, ISP RGB gains, and lens aperture/focus.
 * 2. AF-C continuous Eye-AF performance via the 3-Tier `AsyncPerfProfiler` on both
 *    `scene://mona-lisa` and `scene://milk-frog`.
 */
class AfDarkeningAndAfcEyePerfLiveTest {

    private fun copyDirectory(source: Path, target: Path) {
        Files.walk(source).use { stream ->
            for (src in stream) {
                val rel = source.relativize(src)
                val dst = target.resolve(rel)
                if (Files.isDirectory(src)) {
                    Files.createDirectories(dst)
                } else {
                    Files.createDirectories(dst.parent)
                    Files.copy(src, dst, StandardCopyOption.REPLACE_EXISTING)
                }
            }
        }
    }

    private fun stepBy(rt: EmulatorRuntime, deltaTicks: Long, maxCalls: Int = 500_000) {
        val target = rt.telemetry.virtualTick + deltaTicks
        var calls = 0
        while (rt.telemetry.virtualTick < target && calls < maxCalls) {
            val cont = rt.owner.submit {
                var ok = true
                var batch = 0
                while (ok && batch < 64 && rt.telemetry.virtualTick < target && !rt.session.isSocPoweredOff) {
                    ok = rt.session.stepFast()
                    batch++
                }
                rt.displayBridge.publishAll(rt.host.ports)
                ok
            }.join()
            if (!cont || rt.session.isSocPoweredOff) break
            calls++
        }
    }

    private fun readGuestU32(rt: EmulatorRuntime, address: Long): Int = rt.owner.submit {
        val mem = requireNotNull(rt.host.ports.find("cpu.memory", DmaMemory::class.java))
        val buf = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
        mem.read(address, buf)
        buf.getInt(0)
    }.join()

    private fun patchComp(rt: EmulatorRuntime, id: String, patch: Map<String, Any>) {
        rt.owner.submit {
            rt.host.patchLatestDirect(id, patch, persistToDisk = false)
        }.join()
    }

    private fun tapButton(rt: EmulatorRuntime, key: String, holdTicks: Long, settleTicks: Long) {
        patchComp(rt, "buttons", mapOf(key to true))
        stepBy(rt, holdTicks)
        patchComp(rt, "buttons", mapOf(key to false))
        stepBy(rt, settleTicks)
    }

    private data class ExposureSample(
        val tick: Long,
        val scr: Int,
        val centerLuma: Double,
        val fullLuma: Double,
        val mdsel: Int,
        val flags04: Int,
        val vmax: Int,
        val shr: Int,
        val svr: Int,
        val pgc: Int,
        val pgc2: Int,
        val hcg: Boolean,
        val dgain: Int,
        val movieShr: Int,
        val effShr: Int,
        val effSvr: Int,
        val effVmax: Int,
        val effPgc: Int,
        val effHcg: Boolean,
        val effMdsel: Int,
        val effMovieRows: Int,
        val ccdtg024: Long,
        val ccdtg194: Long,
        val durNs: Long,
        val iso: Int,
        val gainR: Int,
        val gainG: Int,
        val gainB: Int,
        val aperture: Double,
        val focusM: Double,
        val motorBusy: Boolean,
        val faceCount: Int,
        val faceCx: Float,
        val faceCy: Float,
        val pdafDone: Long,
    )

    private fun sampleExposure(rt: EmulatorRuntime, tag: String): ExposureSample = rt.owner.submit {
        rt.displayBridge.publishAll(rt.host.ports)
        val disp = requireNotNull(rt.host.ports.find("display.main", DisplayPort::class.java))
        val w = disp.width
        val h = disp.height
        var centerSum = 0L
        var centerCnt = 0L
        var fullSum = 0L
        var fullCnt = 0L
        if (w > 0 && h > 0) {
            val px = IntArray(w * h)
            if (disp.copyArgb(px)) {
                val x0 = w / 4
                val x1 = (w * 3) / 4
                val y0 = h / 4
                val y1 = (h * 3) / 4
                for (y in 0 until h step 2) {
                    val row = y * w
                    for (x in 0 until w step 2) {
                        val p = px[row + x]
                        val r = (p ushr 16) and 0xFF
                        val g = (p ushr 8) and 0xFF
                        val b = p and 0xFF
                        val luma = (77 * r + 150 * g + 29 * b) ushr 8
                        fullSum += luma
                        fullCnt++
                        if (x in x0 until x1 && y in y0 until y1) {
                            centerSum += luma
                            centerCnt++
                        }
                    }
                }
            }
        }
        val centerLuma = if (centerCnt > 0L) centerSum.toDouble() / centerCnt.toDouble() else 0.0
        val fullLuma = if (fullCnt > 0L) fullSum.toDouble() / fullCnt.toDouble() else 0.0

        val expPort = rt.host.ports.find(Imx461ExposurePort.PORT_ID, Imx461ExposurePort::class.java)
        val effState = expPort?.effectiveExposureState
        val eff = Imx461ExposurePort.computeEffectiveExposure(expPort)
        val c000 = rt.host.ports.find("soc-isp-cmd.c000-words", MmioDevice::class.java)
        val ccdtg024 = c000?.read(0x024L, 4) ?: 0L
        val ccdtg194 = c000?.read(0x194L, 4) ?: 0L
        val color = rt.host.ports.find(IspColorStatePort.PORT_ID, IspColorStatePort::class.java)
        val toneMid = color?.toneCurves?.green?.let { if (it.size > 2048) it[2048] else -1 } ?: -1
        val toneQ1 = color?.toneCurves?.green?.let { if (it.size > 512) it[512] else -1 } ?: -1
        val toneSig = color?.toneCurves?.signature ?: 0L
        val lensSt = rt.session.componentState("lens").orEmpty()
        val ispSt = rt.session.componentState("soc-isp").orEmpty()
        val ispCmdSt = rt.session.componentState("soc-isp-cmd").orEmpty()
        val imxState = ispCmdSt["programmedReply"] as? Map<*, *>
        val pdaf = ispSt["pdaf"] as? Map<*, *>
        val disc = rt.session.discoveryState()
        @Suppress("UNCHECKED_CAST")
        val regions = disc["regions"] as? List<Map<String, Any?>>
        val faceRec = regions?.firstOrNull { it["id"] == "diagnostic.face.fff7c000" }?.get("imageFace7c000") as? Map<*, *>

        val mem = requireNotNull(rt.host.ports.find("cpu.memory", DmaMemory::class.java))
        val scrBuf = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN)
        mem.read(0x01CC6424L, scrBuf)
        val scr = scrBuf.getInt(0)

        val sample = ExposureSample(
            tick = rt.telemetry.virtualTick,
            scr = scr,
            centerLuma = centerLuma,
            fullLuma = fullLuma,
            mdsel = expPort?.mdsel8 ?: -1,
            flags04 = expPort?.modeFlags04 ?: -1,
            vmax = expPort?.vmax12 ?: -1,
            shr = expPort?.shr15 ?: -1,
            svr = expPort?.svr12 ?: -1,
            pgc = expPort?.pgc12 ?: -1,
            pgc2 = expPort?.pgcSecondary12 ?: -1,
            hcg = expPort?.hcgEnabled ?: false,
            dgain = expPort?.dgain8 ?: -1,
            movieShr = expPort?.movieShr15 ?: -1,
            effShr = effState?.shr15 ?: -1,
            effSvr = effState?.svr12 ?: -1,
            effVmax = effState?.vmax12 ?: -1,
            effPgc = effState?.pgc12 ?: -1,
            effHcg = effState?.hcgEnabled ?: false,
            effMdsel = effState?.mdsel8 ?: -1,
            effMovieRows = effState?.movieFrameRows ?: -1,
            ccdtg024 = ccdtg024,
            ccdtg194 = ccdtg194,
            durNs = eff.durationNanos,
            iso = eff.iso,
            gainR = color?.gainR1024 ?: -1,
            gainG = color?.gainG1024 ?: -1,
            gainB = color?.gainB1024 ?: -1,
            aperture = (lensSt["aperture"] as? Number)?.toDouble() ?: Double.NaN,
            focusM = (lensSt["focusDistanceM"] as? Number)?.toDouble() ?: Double.NaN,
            motorBusy = (lensSt["focusMotorBusy"] as? Boolean) ?: false,
            faceCount = (faceRec?.get("lastFaceCount") as? Number)?.toInt() ?: 0,
            faceCx = (faceRec?.get("lastFaceCenterX") as? Number)?.toFloat() ?: -1f,
            faceCy = (faceRec?.get("lastFaceCenterY") as? Number)?.toFloat() ?: -1f,
            pdafDone = (pdaf?.get("completionCount") as? Number)?.toLong() ?: 0L,
        )
        println(
            "[AF-EXP] $tag tick=${sample.tick} scr=0x${sample.scr.toString(16)} " +
                "luma(ctr=${"%.1f".format(sample.centerLuma)}, full=${"%.1f".format(sample.fullLuma)}) " +
                "RAW(md=0x${sample.mdsel.toString(16)} f04=0x${sample.flags04.toString(16)} vmax=${sample.vmax} shr=${sample.shr} svr=${sample.svr} pgc=${sample.pgc} hcg=${sample.hcg} dg=${sample.dgain} mshr=${sample.movieShr}) " +
                "EFF(md=0x${sample.effMdsel.toString(16)} shr=${sample.effShr} svr=${sample.effSvr} vmax=${sample.effVmax} pgc=${sample.effPgc} hcg=${sample.effHcg} mrows=${sample.effMovieRows}) " +
                "TG(024=0x${sample.ccdtg024.toString(16)} 194=0x${sample.ccdtg194.toString(16)}) " +
                "EXP(dur=${sample.durNs} iso=${sample.iso} rgb=${sample.gainR}/${sample.gainG}/${sample.gainB} tone=$toneQ1/$toneMid sig=0x${toneSig.toString(16)}) " +
                "LENS(f=${"%.2f".format(sample.aperture)} dist=${"%.2f".format(sample.focusM)}m busy=${sample.motorBusy}) " +
                "FACE(n=${sample.faceCount} ${"%.0f".format(sample.faceCx)},${"%.0f".format(sample.faceCy)}) pdaf=${sample.pdafDone} imx=$imxState",
        )
        sample
    }.join()

    private fun profilePhase(
        rt: EmulatorRuntime,
        label: String,
        targetVirtualTicks: Long = 54_000_000L,
    ) {
        val stepStallsMs = ArrayList<Double>(4096)
        val startSnap = rt.owner.submit {
            val disp = rt.host.ports.find("display.main", DisplayPort::class.java)
            val cmos = rt.session.componentState("cmos").orEmpty()
            val lens = rt.session.componentState("lens").orEmpty()
            val isp = rt.session.componentState("soc-isp").orEmpty()
            val pdaf = isp["pdaf"] as? Map<*, *>
            val disc = rt.session.discoveryState()
            @Suppress("UNCHECKED_CAST")
            val regions = disc["regions"] as? List<Map<String, Any?>>
            val faceRec = regions?.firstOrNull { it["id"] == "diagnostic.face.fff7c000" }?.get("imageFace7c000") as? Map<*, *>
            longArrayOf(
                disp?.sequence ?: 0L,
                (cmos["framesExposed"] as? Number)?.toLong() ?: 0L,
                (lens["framesFiltered"] as? Number)?.toLong() ?: 0L,
                (pdaf?.get("completionCount") as? Number)?.toLong() ?: 0L,
                (faceRec?.get("pass1Count") as? Number)?.toLong() ?: 0L,
                (faceRec?.get("pass2Count") as? Number)?.toLong() ?: 0L,
            )
        }.join()
        rt.profiler.start(intervalMs = 5L)
        val startWall = System.nanoTime()
        val startTick = rt.telemetry.virtualTick

        val endTick = startTick + targetVirtualTicks
        var batches = 0
        while (rt.telemetry.virtualTick < endTick && batches < 200_000) {
            val cont = rt.owner.submit {
                var ok = true
                var i = 0
                while (ok && i < 16 && rt.telemetry.virtualTick < endTick && !rt.session.isSocPoweredOff) {
                    val t0 = System.nanoTime()
                    ok = rt.session.stepFast()
                    stepStallsMs.add((System.nanoTime() - t0) / 1_000_000.0)
                    i++
                }
                rt.displayBridge.publishAll(rt.host.ports)
                ok
            }.join()
            if (!cont || rt.session.isSocPoweredOff) break
            batches++
        }
        val endWall = System.nanoTime()
        val endTickActual = rt.telemetry.virtualTick
        rt.profiler.stop()
        val textReport = rt.profiler.formatTextReport()
        val endSnap = rt.owner.submit {
            val disp = rt.host.ports.find("display.main", DisplayPort::class.java)
            val cmos = rt.session.componentState("cmos").orEmpty()
            val lens = rt.session.componentState("lens").orEmpty()
            val isp = rt.session.componentState("soc-isp").orEmpty()
            val pdaf = isp["pdaf"] as? Map<*, *>
            val disc = rt.session.discoveryState()
            @Suppress("UNCHECKED_CAST")
            val regions = disc["regions"] as? List<Map<String, Any?>>
            val faceRec = regions?.firstOrNull { it["id"] == "diagnostic.face.fff7c000" }?.get("imageFace7c000") as? Map<*, *>
            longArrayOf(
                disp?.sequence ?: 0L,
                (cmos["framesExposed"] as? Number)?.toLong() ?: 0L,
                (lens["framesFiltered"] as? Number)?.toLong() ?: 0L,
                (pdaf?.get("completionCount") as? Number)?.toLong() ?: 0L,
                (faceRec?.get("pass1Count") as? Number)?.toLong() ?: 0L,
                (faceRec?.get("pass2Count") as? Number)?.toLong() ?: 0L,
            )
        }.join()

        val wallSec = ((endWall - startWall).coerceAtLeast(1L)) / 1_000_000_000.0
        val vSec = (endTickActual - startTick) / 54_000_000.0
        val rtr = vSec / wallSec
        val dispDelta = endSnap[0] - startSnap[0]
        val fps = dispDelta / wallSec
        stepStallsMs.sort()
        fun pct(p: Double): Double {
            if (stepStallsMs.isEmpty()) return 0.0
            val idx = (ceil(stepStallsMs.size * p).toInt() - 1).coerceIn(0, stepStallsMs.lastIndex)
            return stepStallsMs[idx]
        }
        println("================================================================")
        println("[AF-PERF] PHASE=$label")
        println(
            "  wall=${"%.3f".format(wallSec)}s vSec=${"%.3f".format(vSec)}s RTR=${"%.3f".format(rtr)}x " +
                "LV_FPS=${"%.2f".format(fps)} (dispSeq=+$dispDelta) " +
                "stepMs(p50=${"%.3f".format(pct(0.50))}, p95=${"%.3f".format(pct(0.95))}, p99=${"%.3f".format(pct(0.99))}, max=${"%.2f".format(pct(1.0))}, >=10ms=${stepStallsMs.count { it >= 10.0 }}, >=25ms=${stepStallsMs.count { it >= 25.0 }})",
        )
        println(
            "  counts: cmosExposed=+${endSnap[1] - startSnap[1]} lensFiltered=+${endSnap[2] - startSnap[2]} " +
                "pdaf=+${endSnap[3] - startSnap[3]} face(p1=+${endSnap[4] - startSnap[4]}, p2=+${endSnap[5] - startSnap[5]})",
        )
        println(textReport)
        val diagSummary = rt.owner.submit {
            val isp = rt.session.componentState("soc-isp").orEmpty()
            val lens = rt.session.componentState("lens").orEmpty()
            val cmos = rt.session.componentState("cmos").orEmpty()
            val faceRec = (rt.session.discoveryState()["regions"] as? List<*>)
                ?.filterIsInstance<Map<*, *>>()
                ?.firstOrNull { it["id"] == "diagnostic.face.fff7c000" }
                ?.get("imageFace7c000")
            "lens(diag=${lens["opticsBackendDiagnostics"]}, f=${lens["aperture"]}, focusM=${lens["focusDistanceM"]}) " +
                "cmos(asyncOptics=${cmos["asyncOptics"]}) " +
                "isp(liveViewDma=${isp["liveViewDma"]}) face=$faceRec"
        }.join()
        println("  diag=$diagSummary")
        println("================================================================")
    }

    @Test
    fun diagnoseAfDarkeningAndProfileAfcEyeAfOnMonaLisaAndMilkFrog(@TempDir tempRoot: Path) {
        assumeTrue(
            System.getenv("FUJI_RUN_AF_DARK_PERF_LIVE") == "1",
            "Set FUJI_RUN_AF_DARK_PERF_LIVE=1 to run live AF darkening & AF-C Eye-AF profiler",
        )
        val repo = Path.of(System.getProperty("componentProjectRoot"))
        val stagedRoot = listOfNotNull(
            System.getenv("FUJI_STAGED_RELEASE_ROOT")?.takeIf { it.isNotBlank() }?.let { Path.of(it) },
            repo.resolve("build/release-stage/linux-x86_64"),
        ).firstOrNull { Files.isDirectory(it) && Files.isRegularFile(it.resolve("configs/emulator.yaml")) }
        assumeTrue(stagedRoot != null, "Requires staged linux-x86_64 release directory")

        val workRoot = tempRoot.resolve("af-dark-perf-root")
        copyDirectory(stagedRoot!!, workRoot)
        // Overlay freshly built component JARs from this worktree
        val compDir = workRoot.resolve("runtime/compoments")
        for (mod in listOf("cmos", "lens", "soc-isp", "soc-isp-cmd")) {
            val libsDir = repo.resolve("components/$mod/build/libs")
            if (Files.isDirectory(libsDir)) {
                val freshJar = Files.list(libsDir).use { s ->
                    s.filter { it.fileName.toString().startsWith("$mod-") && it.fileName.toString().endsWith(".jar") }
                        .findFirst().orElse(null)
                }
                if (freshJar != null && Files.isRegularFile(freshJar)) {
                    Files.copy(freshJar, compDir.resolve(freshJar.fileName), StandardCopyOption.REPLACE_EXISTING)
                }
            }
        }
        val config = Formats.read(workRoot.resolve("configs/emulator.yaml")) + mapOf(
            "telemetry" to mapOf("enabled" to false),
            "realTimePacer" to mapOf("enabled" to false),
        )

        EmulatorRuntime(workRoot, config, telemetryDisabled = true).use { rt ->
            rt.owner.submit { rt.session.initialize() }.join()

            // Boot OOBE -> Live STILL HUD 0x0100
            for (i in 0 until 70) {
                stepBy(rt, 10_000_000L)
                if (readGuestU32(rt, 0x01CC6424L) == 0x0421) break
            }
            assertEquals(0x0421, readGuestU32(rt, 0x01CC6424L), "Expected OOBE 0x0421")
            tapButton(rt, "menu", 5_000_000L, 45_000_000L)
            tapButton(rt, "down", 5_000_000L, 25_000_000L)
            tapButton(rt, "down", 5_000_000L, 25_000_000L)
            tapButton(rt, "menu", 5_000_000L, 45_000_000L)
            tapButton(rt, "up", 4_000_000L, 12_000_000L)
            tapButton(rt, "menu", 5_000_000L, 45_000_000L)
            tapButton(rt, "menu", 5_000_000L, 40_000_000L)
            for (iter in 0 until 60) {
                stepBy(rt, 6_000_000L)
                if (readGuestU32(rt, 0x01CC6424L) == 0x0100) break
            }
            assertEquals(0x0100, readGuestU32(rt, 0x01CC6424L), "Expected STILL HUD 0x0100")

            // =========================================================================
            // PART 1: STATIC STILL AF-S & AF-C BRIGHTNESS PARITY (motion=off, zero motion noise!)
            // =========================================================================
            patchComp(rt, "cmos", mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://mona-lisa?motion=off&phase=0.0", "loop" to true))
            for (s in 1..14) {
                stepBy(rt, 14_000_000L)
            }
            sampleExposure(rt, "1_MONA_STATIC_AFS_BEFORE_0")
            stepBy(rt, 10_000_000L)
            val afsBefore = sampleExposure(rt, "1_MONA_STATIC_AFS_BEFORE_1")

            patchComp(rt, "buttons", mapOf("afOn" to true))
            val afsSamples = (1..10).map { k ->
                stepBy(rt, 4_000_000L)
                sampleExposure(rt, "1_MONA_STATIC_AFS_AFON_${k}")
            }
            patchComp(rt, "buttons", mapOf("afOn" to false))
            val afsRelSamples = (1..5).map { k ->
                stepBy(rt, 6_000_000L)
                sampleExposure(rt, "1_MONA_STATIC_AFS_REL_${k}")
            }
            val minAfsFull = afsSamples.minOf { it.fullLuma }
            val minAfsRelFull = afsRelSamples.minOf { it.fullLuma }
            val maxAfsRelFull = afsRelSamples.maxOf { it.fullLuma }
            assertTrue(
                minAfsFull >= afsBefore.fullLuma * 0.85,
                "Still AF-S must not darken image: before=${afsBefore.fullLuma}, minDuring=$minAfsFull",
            )
            assertTrue(
                minAfsRelFull >= afsBefore.fullLuma * 0.85 && maxAfsRelFull <= afsBefore.fullLuma * 1.25,
                "Still AF-S release must not flash dark or bright: before=${afsBefore.fullLuma}, rel=[$minAfsRelFull..$maxAfsRelFull]",
            )

            // Switch to AF-C on static Mona Lisa to measure pure AF-C steady-state brightness
            patchComp(rt, "soc-gpio", mapOf("input7" to 24640L)) // AF-C
            stepBy(rt, 24_000_000L)
            val afcBefore = sampleExposure(rt, "1B_MONA_STATIC_AFC_BEFORE")
            patchComp(rt, "buttons", mapOf("afOn" to true))
            val afcSamples = (1..15).map { k ->
                stepBy(rt, 6_000_000L)
                sampleExposure(rt, "1B_MONA_STATIC_AFC_HOLD_${k}")
            }
            patchComp(rt, "buttons", mapOf("afOn" to false))
            val afcRelSamples = (1..5).map { k ->
                stepBy(rt, 6_000_000L)
                sampleExposure(rt, "1B_MONA_STATIC_AFC_REL_${k}")
            }
            val minAfcFull = afcSamples.minOf { it.fullLuma }
            val minAfcRelFull = afcRelSamples.minOf { it.fullLuma }
            assertTrue(
                minAfcFull >= afcBefore.fullLuma * 0.85,
                "Still AF-C must not darken image: before=${afcBefore.fullLuma}, minDuring=$minAfcFull",
            )
            assertTrue(
                minAfcRelFull >= afcBefore.fullLuma * 0.85,
                "Still AF-C release must not flash dark: before=${afcBefore.fullLuma}, minRel=$minAfcRelFull",
            )

            // =========================================================================
            // PART 2: DYNAMIC MONA LISA (AF-C + Face/Eye AF ON) — 3-Tier Profiler
            // =========================================================================
            patchComp(rt, "cmos", mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://mona-lisa", "loop" to true))
            patchComp(rt, "soc-adc", mapOf("fn2Button" to true))
            stepBy(rt, 4_500_000L)
            patchComp(rt, "soc-adc", mapOf("fn2Button" to false))
            stepBy(rt, 40_000_000L)

            sampleExposure(rt, "2_MONA_AFC_EYE_BEFORE")
            profilePhase(rt, "2A_MONA_AFC_IDLE_EYE_ON", targetVirtualTicks = 54_000_000L)

            patchComp(rt, "buttons", mapOf("afOn" to true))
            for (k in 1..6) {
                stepBy(rt, 4_000_000L)
                sampleExposure(rt, "2_MONA_AFC_EYE_HOLD_${k}")
            }
            profilePhase(rt, "2B_MONA_AFC_HOLD_AFON_EYE_ON", targetVirtualTicks = 54_000_000L)
            sampleExposure(rt, "2_MONA_AFC_EYE_HOLD_END")
            patchComp(rt, "buttons", mapOf("afOn" to false))
            for (k in 1..4) {
                stepBy(rt, 8_000_000L)
                sampleExposure(rt, "2_MONA_AFC_EYE_REL_${k}")
            }

            // =========================================================================
            // PART 3: DYNAMIC MILK FROG (AF-C + Face/Eye AF ON) — 3-Tier Profiler
            // =========================================================================
            patchComp(rt, "cmos", mapOf("sourceKind" to "optical-scene", "sourceFile" to "scene://milk-frog", "loop" to true))
            for (s in 1..12) {
                stepBy(rt, 12_000_000L)
            }
            sampleExposure(rt, "3_FROG_AFC_EYE_BEFORE")
            profilePhase(rt, "3A_FROG_AFC_IDLE_EYE_ON", targetVirtualTicks = 54_000_000L)

            patchComp(rt, "buttons", mapOf("afOn" to true))
            for (k in 1..6) {
                stepBy(rt, 4_000_000L)
                sampleExposure(rt, "3_FROG_AFC_EYE_HOLD_${k}")
            }
            profilePhase(rt, "3B_FROG_AFC_HOLD_AFON_EYE_ON", targetVirtualTicks = 54_000_000L)
            sampleExposure(rt, "3_FROG_AFC_EYE_HOLD_END")
            patchComp(rt, "buttons", mapOf("afOn" to false))
            for (k in 1..4) {
                stepBy(rt, 8_000_000L)
                sampleExposure(rt, "3_FROG_AFC_EYE_REL_${k}")
            }
        }
    }
}
