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
        assertFalse(html.contains("http://"), "HTML report must have zero external http:// CDN references")
        assertFalse(html.contains("https://"), "HTML report must have zero external https:// CDN references")
        assertFalse(html.contains("evil</script>"), "Inline JSON must escape </script> sequences")
        assertTrue(html.contains("evil<\\/script>"))
        assertTrue(html.contains("fuji-profiler-data"))
        assertTrue(html.contains("VULKAN_GPU"))
        assertTrue(html.contains("/api/profiler/report"), "HTML report must include live JSON polling endpoint")
        assertTrue(html.contains("/api/profiler/start"), "HTML report must include live profiler start control")
        assertTrue(html.contains("/api/profiler/stop"), "HTML report must include live profiler stop control")
        assertTrue(html.contains("/api/profiler/reset"), "HTML report must include live profiler reset control")
        assertTrue(html.contains("Offline Snapshot"), "HTML report must support offline file: snapshot mode")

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

            val exportResp = client.send(
                HttpRequest.newBuilder(URI.create("http://127.0.0.1:$port/api/profiler/export-html"))
                    .POST(HttpRequest.BodyPublishers.noBody())
                    .build(),
                HttpResponse.BodyHandlers.ofString(),
            )
            assertEquals(200, exportResp.statusCode(), exportResp.body())
            val exportParsed = Formats.json.readValue(exportResp.body(), Map::class.java)
            assertEquals(true, exportParsed["ok"], exportResp.body())
            assertTrue(exportParsed["fileName"].toString().endsWith(".html"), exportResp.body())
        }
        profiler.close()
    }
}
