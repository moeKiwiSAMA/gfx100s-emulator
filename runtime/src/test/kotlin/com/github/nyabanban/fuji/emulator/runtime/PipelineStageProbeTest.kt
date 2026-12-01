package com.github.nyabanban.fuji.emulator.runtime

import com.github.nyabanban.fuji.emulator.api.ControlClient
import com.github.nyabanban.fuji.emulator.api.PipelineStage
import com.github.nyabanban.fuji.emulator.api.PipelineStageProbe
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.net.URI
import java.net.http.HttpClient
import java.net.http.HttpRequest
import java.net.http.HttpResponse
import java.nio.file.Files
import java.nio.file.Path
import java.util.concurrent.CompletableFuture
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertTrue

class PipelineStageProbeTest {
    @Test
    fun nestedStagesAttributeExclusiveTimeWithZeroDoubleCounting() {
        var fakeClock = 1_000_000L
        val telemetry = FirmwareTelemetry(clockNanos = { fakeClock })

        // Enter CPU_JIT at t=1_000_000
        val cpuTok = telemetry.enterStage(PipelineStage.CPU_JIT)
        fakeClock += 2_000L // 2 us in CPU_JIT

        // Nested VPU inside MMIO upcall during CPU_JIT
        val vpuTok = telemetry.enterStage(PipelineStage.VPU)
        fakeClock += 5_000L // 5 us in VPU

        // Deeply nested SCALER inside VPU
        val scTok = telemetry.enterStage(PipelineStage.SCALER)
        fakeClock += 1_500L // 1.5 us in SCALER
        telemetry.exitStage(PipelineStage.SCALER, scTok)

        fakeClock += 500L // 0.5 us more in VPU
        telemetry.exitStage(PipelineStage.VPU, vpuTok)

        fakeClock += 3_000L // 3 us more in CPU_JIT
        telemetry.exitStage(PipelineStage.CPU_JIT, cpuTok)

        // Total wall time = 2000 + 5000 + 1500 + 500 + 3000 = 12_000 ns
        val snap = telemetry.snapshotStages()
        assertEquals(5_000L, snap.totalNanos[PipelineStage.CPU_JIT], "CPU_JIT must exclude nested VPU+SCALER")
        assertEquals(5_500L, snap.totalNanos[PipelineStage.VPU], "VPU must exclude nested SCALER")
        assertEquals(1_500L, snap.totalNanos[PipelineStage.SCALER], "SCALER exclusive time")
        assertEquals(
            12_000L,
            snap.totalNanos[PipelineStage.CPU_JIT] + snap.totalNanos[PipelineStage.VPU] + snap.totalNanos[PipelineStage.SCALER],
            "Sum of nested exclusive stages must exactly equal total wall time",
        )
        assertEquals(1L, snap.callCounts[PipelineStage.CPU_JIT])
        assertEquals(1L, snap.callCounts[PipelineStage.VPU])
        assertEquals(1L, snap.callCounts[PipelineStage.SCALER])
        assertEquals(12_000L, snap.maxNanos[PipelineStage.CPU_JIT], "maxNanos tracks peak call span")
        assertEquals(7_000L, snap.maxNanos[PipelineStage.VPU])
        assertEquals(1_500L, snap.maxNanos[PipelineStage.SCALER])
    }

    @Test
    @Suppress("UNCHECKED_CAST")
    fun tier0AlwaysOnStageBreakdownPopulatesWithoutStartingDeepProfiler() {
        var now = 10_000_000_000L
        val telemetry = FirmwareTelemetry(clockNanos = { now })
        val pacer = RealTimePacer(ticksPerRealSecond = 54_000_000.0, targetRatio = 1.0, uncapped = true)
        val profiler = AsyncPerfProfiler(
            telemetry = telemetry,
            clockNanos = { now },
            pacerProvider = { pacer },
        )

        // Deep profiler is NOT started (Tier 1 & Tier 2 OFF)
        assertFalse(profiler.isRunning())
        assertFalse(telemetry.perfProfilingEnabled)

        telemetry.setIspBackend(PipelineStage.BACKEND_CPU_SIMD)
        // Simulate 1.0s window: 500ms CPU_JIT, 200ms ISP_CMOS, 100ms VPU, 50ms SCALER, 50ms RENDER, 20ms IO_AUDIO, 80ms MMIO_SCHED
        val cpuTok = telemetry.enterStage(PipelineStage.CPU_JIT)
        now += 500_000_000L
        telemetry.exitStage(PipelineStage.CPU_JIT, cpuTok)

        val ispTok = telemetry.enterStage(PipelineStage.ISP_CMOS)
        now += 200_000_000L
        telemetry.exitStage(PipelineStage.ISP_CMOS, ispTok)

        val vpuTok = telemetry.enterStage(PipelineStage.VPU)
        now += 100_000_000L
        telemetry.exitStage(PipelineStage.VPU, vpuTok)

        val scTok = telemetry.enterStage(PipelineStage.SCALER)
        now += 50_000_000L
        telemetry.exitStage(PipelineStage.SCALER, scTok)

        val rndTok = telemetry.enterStage(PipelineStage.RENDER)
        now += 50_000_000L
        telemetry.exitStage(PipelineStage.RENDER, rndTok)

        val ioTok = telemetry.enterStage(PipelineStage.IO_AUDIO)
        now += 20_000_000L
        telemetry.exitStage(PipelineStage.IO_AUDIO, ioTok)

        now += 80_000_000L // unprobed MMIO/scheduler overhead
        telemetry.virtualTick = 54_000_000L
        telemetry.attempts = 200_000_000L

        val stats = profiler.speedStats(now)
        val pb = stats["pipelineBreakdown"] as Map<String, Any?>
        assertEquals("tier0_probes", pb["source"])
        assertEquals("CPU_SIMD", pb["ispBackend"])
        assertEquals(50.0, (pb["cpuPct"] as Number).toDouble(), 0.2)
        assertEquals(20.0, (pb["ispPct"] as Number).toDouble(), 0.2)
        assertEquals(10.0, (pb["vpuPct"] as Number).toDouble(), 0.2)
        assertEquals(5.0, (pb["scalerPct"] as Number).toDouble(), 0.2)
        assertEquals(5.0, (pb["renderPct"] as Number).toDouble(), 0.2)
        assertEquals(2.0, (pb["ioAudioPct"] as Number).toDouble(), 0.2)
        assertEquals(8.0, (pb["mmioPct"] as Number).toDouble(), 0.2)
        val stages = pb["stages"] as List<Map<String, Any?>>
        assertEquals(PipelineStage.COUNT, stages.size)
        profiler.close()
    }

    @Test
    @Suppress("UNCHECKED_CAST")
    fun tier2SampleStacksToggleControlsStackCaptureAndPopulatesBoundedCallTree() {
        val telemetry = FirmwareTelemetry()
        var ownerStackReads = 0
        val profiler = AsyncPerfProfiler(
            telemetry = telemetry,
            ownerThreadProvider = {
                ownerStackReads++
                Thread.currentThread()
            },
        )

        // Start Tier 1 ONLY (sampleStacks = false): zero thread stackTrace reads!
        val startedNoStacks = profiler.start(intervalMs = 50L, sampleStacks = false)
        assertEquals(false, startedNoStacks["sampleStacks"])
        assertFalse(profiler.isStackSamplingEnabled())
        ownerStackReads = 0
        profiler.sampleOnce()
        assertEquals(0, ownerStackReads, "Tier 1 only must never read ownerThread.stackTrace")
        val noStackReport = profiler.stop()
        assertEquals(false, noStackReport["sampleStacks"])
        assertTrue((noStackReport["topHostSelfFrames"] as List<*>).isEmpty())

        // Start Tier 1 + Tier 2 (sampleStacks = true): captures flat frames + prefix call tree!
        val startedWithStacks = profiler.start(intervalMs = 50L, sampleStacks = true)
        assertEquals(true, startedWithStacks["sampleStacks"])
        telemetry.recordSliceDeadlineCap("components.dma.DmaFactory")
        telemetry.sliceStopReasons[0] += 10L
        telemetry.sliceStopReasons[1] += 2L
        profiler.sampleOnce()
        val fullReport = profiler.stop()
        assertTrue(ownerStackReads > 0)
        val tree = fullReport["callTree"] as Map<String, Any?>
        assertTrue(((tree["totalSamples"] as Number).toLong()) >= 1L)
        assertTrue(((fullReport["callTreeNodes"] as Number).toInt()) in 2..AsyncPerfProfiler.MAX_CALL_TREE_NODES)
        val sliceDiag = fullReport["sliceDiagnostics"] as Map<String, Any?>
        val caps = sliceDiag["topCapDevices"] as List<Map<String, Any?>>
        assertEquals("components.dma.DmaFactory", caps.first()["device"])
        profiler.close()
    }

    @Test
    fun tier0ProbeOverheadIsNegligibleAtFrameRates() {
        val telemetry = FirmwareTelemetry()
        // Warm up JIT
        repeat(5_000) {
            val t = telemetry.enterStage(PipelineStage.ISP_CMOS)
            telemetry.exitStage(PipelineStage.ISP_CMOS, t)
        }
        // Measure 500 frame-boundary enter/exit pairs (~1 second of 250 Hz frame + job boundaries)
        val t0 = System.nanoTime()
        repeat(500) {
            val tok = telemetry.enterStage(PipelineStage.ISP_CMOS)
            telemetry.exitStage(PipelineStage.ISP_CMOS, tok)
        }
        val elapsedNanos = System.nanoTime() - t0
        // 500 boundary calls/sec must take well under 5 ms (0.5% of 1 second; typically ~0.02 ms)
        assertTrue(elapsedNanos < 5_000_000L, "Tier 0 500Hz probe overhead exceeded 0.5%: ${elapsedNanos / 1_000_000.0} ms")
        assertTrue(PipelineStageProbe.NOOP.enterStage(PipelineStage.CPU_JIT) == 0L)
    }

    @Test
    fun htmlReportIsSelfContainedEscapedAndServedOverHttp(@TempDir tmp: Path) {
        val telemetry = FirmwareTelemetry()
        telemetry.setIspBackend(PipelineStage.BACKEND_VULKAN_GPU)
        val profiler = AsyncPerfProfiler(
            telemetry = telemetry,
            ownerThreadProvider = { Thread.currentThread() },
        )
        profiler.start(intervalMs = 100L, sampleStacks = true)
        telemetry.recordSliceDeadlineCap("evil</script><!--cap")
        profiler.sampleOnce()
        profiler.stop()

        val html = profiler.renderHtmlReport()
        assertTrue(html.startsWith("<!DOCTYPE html>"))
        assertFalse(html.contains("src=\"http"), "HTML report must have zero external script/img CDN loads")
        assertFalse(html.contains("jsdelivr"), "HTML report must not reference external jsdelivr CDN")
        assertFalse(html.contains("unpkg"), "HTML report must not reference external unpkg CDN")
        assertFalse(html.contains("evil</script>"), "Inline JSON must escape </script> sequences")
        assertTrue(html.contains("evil<\\/script>"))
        assertTrue(html.contains("fuji-profiler-data"))
        assertTrue(html.contains("VULKAN_GPU"))
        assertTrue(html.contains("GFX100S EMULATOR PROFILER"), "HTML report must include Neo-Swiss masthead title")
        assertTrue(html.contains("stampHeader") && html.contains("stampCores"), "HTML report must include animated Canvas stamps")
        assertTrue(html.contains("speedCanvas"), "HTML report must include native Canvas Speed Timeline")
        assertTrue(html.contains("callTreeHost"), "HTML report must include Interactive JVM Call Tree")
        assertTrue(html.contains("jitCacheCard"), "HTML report must include JIT Cache & Fastmem card")
        assertTrue(html.contains("/api/profiler/report"), "HTML report must include live JSON polling endpoint")
        assertTrue(html.contains("/api/profiler/start"), "HTML report must include live profiler start control")
        assertTrue(html.contains("/api/profiler/stop"), "HTML report must include live profiler stop control")
        assertTrue(html.contains("/api/profiler/reset"), "HTML report must include live profiler reset control")
        assertTrue(html.contains("timeWindowBar"), "HTML report must include interactive Time-Window bar")
        assertTrue(html.contains("data-w=\"300\""), "HTML report must include 5m (300s) time-window preset")
        assertTrue(html.contains("btnMarkT0"), "HTML report must include Mark T0 -> Latest control")
        assertTrue(html.contains("btnPickRange"), "HTML report must include Pick [From..To] control")
        assertTrue(html.contains("'SNAPSHOT'"), "HTML report must support offline file: snapshot mode")

        // Section 6 Anti-Regression Redlines on template chrome (exclude embedded JSON payload)
        val templateChrome = html.replace(
            Regex("""<script id="fuji-profiler-data" type="application/json">.*?</script>""", RegexOption.DOT_MATCHES_ALL),
            "",
        )
        assertFalse(Regex("Tier\\s*[012]", RegexOption.IGNORE_CASE).containsMatchIn(templateChrome), "Must not reintroduce Tier 0/1/2 labels")
        assertFalse(templateChrome.contains("SMP-MT"), "Must not display SMP-MT label")
        assertFalse(templateChrome.contains("d3-flame-graph"), "Must not reintroduce legacy D3 Flame Graph")
        assertFalse(templateChrome.contains("Source: tier0_probes"), "Must not display Source: tier0_probes")
        assertFalse(templateChrome.contains("Low–High") || templateChrome.contains("Low-High"), "Must not display Low-High legend")
        assertFalse(templateChrome.contains("btnPauseLive"), "Must not include Pause button")
        assertTrue(
            Regex("border-radius\\s*:\\s*([^;]+)").findAll(templateChrome).all { m ->
                m.groupValues[1].trim().startsWith("0")
            },
            "Must enforce border-radius: 0 everywhere",
        )

        val exported = profiler.exportHtmlReport(tmp)
        assertNotNull(exported)
        assertTrue(Files.isRegularFile(exported))
        assertTrue(exported.fileName.toString().startsWith("fuji-profiler-"))
        assertTrue(exported.fileName.toString().endsWith(".html"))

        val stubControl = object : ControlClient {
            override fun snapshot(): CompletableFuture<Map<String, Any?>> = CompletableFuture.completedFuture(emptyMap())
            override fun patch(id: String, revision: Long, changes: Map<String, Any>): CompletableFuture<Map<String, Any?>> =
                CompletableFuture.completedFuture(emptyMap())
        }
        ControlServer(control = stubControl, port = 0, profiler = profiler, profilerLogsDir = tmp).use { server ->
            val port = server.address.port
            val client = HttpClient.newHttpClient()
            val htmlResp = client.send(
                HttpRequest.newBuilder(URI.create("http://127.0.0.1:$port/api/profiler/report.html")).GET().build(),
                HttpResponse.BodyHandlers.ofString(),
            )
            assertEquals(200, htmlResp.statusCode())
            assertTrue(htmlResp.headers().firstValue("Content-Type").orElse("").contains("text/html"))
            assertTrue(htmlResp.body().contains("fuji-profiler-data"))

            val startNoStacks = client.send(
                HttpRequest.newBuilder(URI.create("http://127.0.0.1:$port/api/profiler/start?intervalMs=25&sampleStacks=false"))
                    .POST(HttpRequest.BodyPublishers.noBody())
                    .build(),
                HttpResponse.BodyHandlers.ofString(),
            )
            assertEquals(200, startNoStacks.statusCode(), startNoStacks.body())
            val startParsed = Formats.json.readValue(startNoStacks.body(), Map::class.java)
            assertEquals(false, startParsed["sampleStacks"], startNoStacks.body())
            profiler.stop()

            val startTier2Alias = client.send(
                HttpRequest.newBuilder(URI.create("http://127.0.0.1:$port/api/profiler/start"))
                    .header("Content-Type", "application/json")
                    .POST(HttpRequest.BodyPublishers.ofString("""{"intervalMs":25,"tier2":false}"""))
                    .build(),
                HttpResponse.BodyHandlers.ofString(),
            )
            assertEquals(200, startTier2Alias.statusCode(), startTier2Alias.body())
            val startTier2Parsed = Formats.json.readValue(startTier2Alias.body(), Map::class.java)
            assertEquals(false, startTier2Parsed["sampleStacks"], startTier2Alias.body())
            profiler.stop()

            val exportResp = client.send(
                HttpRequest.newBuilder(URI.create("http://127.0.0.1:$port/api/profiler/export-html"))
                    .header("Content-Type", "application/json")
                    .POST(HttpRequest.BodyPublishers.ofString("""{"windowSec":15}"""))
                    .build(),
                HttpResponse.BodyHandlers.ofString(),
            )
            assertEquals(200, exportResp.statusCode(), exportResp.body())
            val exportParsed = Formats.json.readValue(exportResp.body(), Map::class.java)
            assertEquals(true, exportParsed["ok"], exportParsed.toString())
            assertTrue(exportParsed["fileName"].toString().endsWith(".html"), exportResp.body())

            val windowedJsonResp = client.send(
                HttpRequest.newBuilder(URI.create("http://127.0.0.1:$port/api/profiler/report?windowSec=5")).GET().build(),
                HttpResponse.BodyHandlers.ofString(),
            )
            assertEquals(200, windowedJsonResp.statusCode(), windowedJsonResp.body())
            val windowedMap = Formats.json.readValue(windowedJsonResp.body(), Map::class.java)
            @Suppress("UNCHECKED_CAST")
            val winMeta = windowedMap["window"] as Map<String, Any?>
            assertEquals("LAST_SECONDS", winMeta["mode"])
            assertEquals(5, (winMeta["windowSec"] as Number).toInt())
        }
        profiler.close()
    }

    @Test
    @Suppress("UNCHECKED_CAST")
    fun timeWindowSlicingIsolatesLastSecondsSinceEpochAndExplicitRange() {
        var now = 5_000_000_000L
        val telemetry = FirmwareTelemetry(clockNanos = { now }).also { it.markSessionStarted(now) }
        val pacer = RealTimePacer(ticksPerRealSecond = 54_000_000.0, targetRatio = 1.0, uncapped = true)
        var syntheticLeafClass = "com.github.nyabanban.fuji.emulator.isp.PhaseAIsp"
        val fakeThread = object : Thread("fake-owner") {
            override fun getStackTrace(): Array<StackTraceElement> = arrayOf(
                StackTraceElement(syntheticLeafClass, "pump", "Fake.kt", 10),
                StackTraceElement("com.github.nyabanban.fuji.emulator.desktop.FirmwareSession", "stepFast", "FirmwareSession.kt", 100),
            )
        }
        val profiler = AsyncPerfProfiler(
            telemetry = telemetry,
            ownerThreadProvider = { fakeThread },
            clockNanos = { now },
            pageNameResolver = { base ->
                when (base) {
                    0xFFF73000L -> "soc-isp"
                    0xFFF90000L -> "soc-vpu"
                    0xFFFA9000L -> "soc-lcdc"
                    else -> "other"
                }
            },
            pacerProvider = { pacer },
        )

        profiler.start(intervalMs = 1000L, sampleStacks = true)

        // Seconds 0..3: Phase A (1.0x speed, ISP_CMOS, 0xFFF73000, isp.PhaseAIsp)
        repeat(3) {
            val tok = telemetry.enterStage(PipelineStage.ISP_CMOS)
            now += 1_000_000_000L
            telemetry.exitStage(PipelineStage.ISP_CMOS, tok)
            telemetry.virtualTick += 54_000_000L
            telemetry.attempts += 40_000_000L
            telemetry.recordMmioAccess(0xFFF73100L, isWrite = true, elapsedNanos = 5_000L)
            profiler.sampleOnce(now)
        }

        val markT3 = profiler.currentEpochMs(now)

        // Seconds 3..6: Phase B (0.5x speed, VPU, 0xFFF90000, vpu.PhaseBVpu)
        syntheticLeafClass = "com.github.nyabanban.fuji.emulator.vpu.PhaseBVpu"
        repeat(3) {
            val tok = telemetry.enterStage(PipelineStage.VPU)
            now += 1_000_000_000L
            telemetry.exitStage(PipelineStage.VPU, tok)
            telemetry.virtualTick += 27_000_000L
            telemetry.attempts += 80_000_000L
            telemetry.recordMmioAccess(0xFFF90200L, isWrite = true, elapsedNanos = 8_000L)
            profiler.sampleOnce(now)
        }

        val markT6 = profiler.currentEpochMs(now)

        // Seconds 6..8: Phase C (2.0x speed, RENDER, 0xFFFA9000, vglib.PhaseCRender)
        syntheticLeafClass = "com.github.nyabanban.fuji.emulator.vglib.PhaseCRender"
        repeat(2) {
            val tok = telemetry.enterStage(PipelineStage.RENDER)
            now += 1_000_000_000L
            telemetry.exitStage(PipelineStage.RENDER, tok)
            telemetry.virtualTick += 108_000_000L
            telemetry.attempts += 60_000_000L
            telemetry.recordMmioAccess(0xFFFA9100L, isWrite = false, elapsedNanos = 4_000L)
            profiler.sampleOnce(now)
        }

        // Flush the 8th second bucket cleanly
        profiler.speedStats(now)

        // 1. ALL window covers all 8 seconds
        val allRep = profiler.reportMap(AsyncPerfProfiler.WindowSpec.ALL)
        assertEquals(8.0, (allRep["wallSeconds"] as Number).toDouble(), 0.05)

        // 2. LAST_SECONDS(2) isolates Seconds 6..8 (Phase C: 2.0x speed, RENDER ~100%, 0xFFFA9000, PhaseCRender)
        val last2Rep = profiler.reportMap(AsyncPerfProfiler.WindowSpec.LastSeconds(2))
        assertEquals(2.0, (last2Rep["wallSeconds"] as Number).toDouble(), 0.05)
        assertEquals(2.0, (last2Rep["realTimeRatio"] as Number).toDouble(), 0.05)
        val pbLast2 = last2Rep["pipelineBreakdown"] as Map<String, Any?>
        assertTrue((pbLast2["renderPct"] as Number).toDouble() >= 95.0, "Expected RENDER stage dominance in last 2s: $pbLast2")
        assertEquals(0.0, (pbLast2["ispPct"] as Number).toDouble(), 0.1)
        assertEquals(0.0, (pbLast2["vpuPct"] as Number).toDouble(), 0.1)
        val pagesLast2 = last2Rep["topMmioPages"] as List<Map<String, Any?>>
        assertEquals(1, pagesLast2.size)
        assertEquals("0xFFFA9000", pagesLast2.single()["pageBaseHex"])
        val treeLast2Json = Formats.json.writeValueAsString(last2Rep["callTree"])
        assertTrue(treeLast2Json.contains("PhaseCRender"), treeLast2Json)
        assertFalse(treeLast2Json.contains("PhaseAIsp"), treeLast2Json)

        // 3. SINCE_EPOCH(markT3) ("T0 -> Latest") isolates Seconds 3..8 (VPU + RENDER only; excludes Phase A ISP!)
        val sinceT3Rep = profiler.reportMap(AsyncPerfProfiler.WindowSpec.SinceEpoch(markT3))
        assertEquals(5.0, (sinceT3Rep["wallSeconds"] as Number).toDouble(), 0.05)
        val pbSince = sinceT3Rep["pipelineBreakdown"] as Map<String, Any?>
        assertEquals(0.0, (pbSince["ispPct"] as Number).toDouble(), 0.1)
        assertTrue((pbSince["vpuPct"] as Number).toDouble() > 50.0)
        assertTrue((pbSince["renderPct"] as Number).toDouble() > 35.0)
        val pagesSince = (sinceT3Rep["topMmioPages"] as List<Map<String, Any?>>).map { it["pageBaseHex"] }.toSet()
        assertEquals(setOf("0xFFF90000", "0xFFFA9000"), pagesSince)

        // 4. RANGE(markT3, markT6) isolates Seconds 3..6 (Phase B: 0.5x speed, VPU ~100%, 0xFFF90000, PhaseBVpu)
        val rangeRep = profiler.reportMap(AsyncPerfProfiler.WindowSpec.Range(markT3, markT6))
        assertEquals(3.0, (rangeRep["wallSeconds"] as Number).toDouble(), 0.05)
        assertEquals(0.5, (rangeRep["realTimeRatio"] as Number).toDouble(), 0.05)
        val pbRange = rangeRep["pipelineBreakdown"] as Map<String, Any?>
        assertTrue((pbRange["vpuPct"] as Number).toDouble() >= 95.0, "Expected VPU dominance in 3..6s range: $pbRange")
        val treeRangeJson = Formats.json.writeValueAsString(rangeRep["callTree"])
        assertTrue(treeRangeJson.contains("PhaseBVpu"), treeRangeJson)
        assertFalse(treeRangeJson.contains("PhaseAIsp"), treeRangeJson)
        assertFalse(treeRangeJson.contains("PhaseCRender"), treeRangeJson)

        profiler.close()
        pacer.close()
    }

    @Test
    @Suppress("UNCHECKED_CAST")
    fun reportMapComputesCumulativeStartToStopTier0BreakdownAcrossMultiWindowRun() {
        var now = 5_000_000_000L
        val telemetry = FirmwareTelemetry(clockNanos = { now })
        val pacer = RealTimePacer(ticksPerRealSecond = 54_000_000.0, targetRatio = 1.0, uncapped = true)
        val profiler = AsyncPerfProfiler(
            telemetry = telemetry,
            clockNanos = { now },
            pacerProvider = { pacer },
        )
        profiler.start(intervalMs = 100L, sampleStacks = false)
        // First 2.0s: 1.0s VPU + 1.0s SCALER
        val vpuTok = telemetry.enterStage(PipelineStage.VPU)
        now += 1_000_000_000L
        telemetry.exitStage(PipelineStage.VPU, vpuTok)
        val scTok = telemetry.enterStage(PipelineStage.SCALER)
        now += 1_000_000_000L
        telemetry.exitStage(PipelineStage.SCALER, scTok)
        profiler.speedStats(now) // Advance rolling speed window past VPU+SCALER

        // Next 2.0s: 2.0s CPU_JIT only
        val cpuTok = telemetry.enterStage(PipelineStage.CPU_JIT)
        now += 2_000_000_000L
        telemetry.exitStage(PipelineStage.CPU_JIT, cpuTok)
        telemetry.virtualTick = 216_000_000L
        profiler.speedStats(now)

        val report = profiler.stop()
        val pb = report["pipelineBreakdown"] as Map<String, Any?>
        assertEquals("tier0_probes_cumulative", pb["source"])
        assertEquals(50.0, (pb["cpuPct"] as Number).toDouble(), 0.5)
        assertEquals(25.0, (pb["vpuPct"] as Number).toDouble(), 0.5)
        assertEquals(25.0, (pb["scalerPct"] as Number).toDouble(), 0.5)
        profiler.close()
    }
}
