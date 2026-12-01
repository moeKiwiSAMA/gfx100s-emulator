package com.github.nyabanban.fuji.emulator.runtime

import com.github.nyabanban.fuji.emulator.api.ControlClient
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.net.URI
import java.net.http.HttpClient
import java.net.http.HttpRequest
import java.net.http.HttpResponse
import java.nio.file.Files
import java.nio.file.Path
import java.util.concurrent.CompletableFuture
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicLong
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertTrue

class AsyncPerfProfilerTest {
    private class StubControlClient : ControlClient {
        override fun snapshot(): CompletableFuture<Map<String, Any?>> =
            CompletableFuture.completedFuture(mapOf("components" to emptyList<Any>()))

        override fun patch(id: String, revision: Long, changes: Map<String, Any>): CompletableFuture<Map<String, Any?>> =
            CompletableFuture.completedFuture(emptyMap())
    }

    @Test
    fun disabledByDefaultHasZeroIntrusionAndBaselineReportsZeros() {
        val telemetry = FirmwareTelemetry()
        assertFalse(telemetry.perfProfilingEnabled, "Profiler must default to OFF for zero discovery/strict intrusion")
        assertEquals(0L, telemetry.sliceCount)
        assertEquals(0L, telemetry.mmioCalls)
        assertEquals(0L, telemetry.cpuNativeNanos)

        AsyncPerfProfiler(telemetry).use { profiler ->
            assertFalse(profiler.isRunning())
            val report = profiler.reportMap()
            assertEquals(false, report["active"])
            assertEquals(0L, report["totalSamples"])
            assertEquals(0L, report["attemptsDelta"])
            assertEquals(0L, report["virtualTicksDelta"])
            assertFalse(telemetry.perfProfilingEnabled)
        }
    }

    @Test
    @Suppress("UNCHECKED_CAST")
    fun deterministicSamplingAggregatesRtrMipsWfiMmioPagesHostFramesAndGuestPcs(@TempDir tempDir: Path) {
        val telemetry = FirmwareTelemetry()
        var now = 1_000_000_000L
        val logged = mutableListOf<String>()
        val pageLabels = mapOf(
            0xFFF3C000L to "soc-timer/soc-dma",
            0xFFFF1000L to "soc-gic",
        )
        val profiler = AsyncPerfProfiler(
            telemetry = telemetry,
            ownerThreadProvider = { Thread.currentThread() },
            ticksPerRealSecond = 54_000_000.0,
            clockNanos = { now },
            pageNameResolver = { pageLabels[it] },
            infoSink = logged::add,
        )

        // Pre-existing activity before profiler starts must be excluded by baseline delta math!
        telemetry.attempts = 1_000_000L
        telemetry.virtualTick = 1_000_000L
        telemetry.sliceCount = 50L
        telemetry.sliceExecutedInstructions = 1_000_000L
        telemetry.recordMmioAccess(0xFFF3C348L, false, 1000L)

        // Simulate deterministic profiling window without background thread races:
        // Capture baseline via sampleOnce at t0, then advance 2.0 wall seconds.
        telemetry.markSessionStarted(now)
        telemetry.perfProfilingEnabled = true
        telemetry.currentCore = 0
        telemetry.currentPc = 0x01234000L
        telemetry.currentPhase = FirmwareTelemetry.PHASE_CPU_NATIVE
        telemetry.markStage(FirmwareStage.STAGE_2_KERNEL_RTOS)
        profiler.sampleOnce(now)

        // Advance 1.0s wall time: 20M instructions executed + 34M WFI skipped = 54M virtual ticks (exact 1.0x RTR over 1s!)
        now += TimeUnit.SECONDS.toNanos(1L)
        telemetry.attempts += 20_000_000L
        telemetry.virtualTick += 54_000_000L
        telemetry.cpuNativeNanos += 600_000_000L
        telemetry.wfiJumpNanos += 50_000_000L
        telemetry.wfiJumpCount += 100L
        telemetry.wfiSkippedTicks += 34_000_000L
        telemetry.sliceCount += 1_000L
        telemetry.sliceExecutedInstructions += 20_000_000L
        repeat(7) { telemetry.recordMmioAccess(0xFFF3C348L, false, 2000L) }
        repeat(3) { telemetry.recordMmioAccess(0xFFFF100CL, true, 4000L) }

        telemetry.currentPc = 0x01234000L
        telemetry.currentPhase = FirmwareTelemetry.PHASE_CPU_NATIVE
        profiler.sampleOnce(now)

        telemetry.currentPc = 0x00040500L
        telemetry.currentPhase = FirmwareTelemetry.PHASE_MMIO_UPCALL
        profiler.sampleOnce(now)

        val report = profiler.reportMap()
        assertEquals(3L, report["totalSamples"])
        assertEquals(1.0, (report["wallSeconds"] as Number).toDouble(), 1e-3)
        assertEquals(54_000_000L, report["virtualTicksDelta"])
        assertEquals(1.0, (report["virtualSeconds"] as Number).toDouble(), 1e-3)
        assertEquals(1.0, (report["realTimeRatio"] as Number).toDouble(), 1e-3)
        assertEquals(20_000_000L, report["attemptsDelta"])
        assertEquals(20.0, (report["avgMips"] as Number).toDouble(), 1e-2)

        val slice = report["sliceMetrics"] as Map<String, Any?>
        assertEquals(1_000L, slice["sliceCount"])
        assertEquals(20_000.0, (slice["avgNativeSliceInstructions"] as Number).toDouble(), 1e-2)
        assertEquals(60.0, (slice["cpuNativePct"] as Number).toDouble(), 1e-2)
        assertEquals(100L, slice["wfiJumpCount"])
        assertEquals(34_000_000L, slice["wfiSkippedTicks"])
        assertEquals(62.96, (slice["wfiRatioPct"] as Number).toDouble(), 0.05)

        val mmio = report["mmioMetrics"] as Map<String, Any?>
        assertEquals(10L, mmio["totalCalls"])
        assertEquals(7L, mmio["reads"])
        assertEquals(3L, mmio["writes"])

        val pages = report["topMmioPages"] as List<Map<String, Any?>>
        assertEquals(2, pages.size)
        assertEquals("0xFFF3C000", pages[0]["pageBaseHex"])
        assertEquals("soc-timer/soc-dma", pages[0]["device"])
        assertEquals(7L, pages[0]["totalHits"])
        assertEquals("0xFFFF1000", pages[1]["pageBaseHex"])
        assertEquals("soc-gic", pages[1]["device"])
        assertEquals(3L, pages[1]["totalHits"])

        val pcs = report["topGuestPcs"] as List<Map<String, Any?>>
        assertEquals("0x01234000", pcs[0]["pcHex"])
        assertEquals(2L, pcs[0]["samples"])
        assertEquals("0x00040500", pcs[1]["pcHex"])
        assertEquals(1L, pcs[1]["samples"])

        val selfFrames = report["topHostSelfFrames"] as List<Map<String, Any?>>
        assertTrue(selfFrames.isNotEmpty(), "Expected host stack self frames to be collected")

        val exported = profiler.exportReport(tempDir)
        assertNotNull(exported)
        assertTrue(Files.isRegularFile(exported))
        val text = Files.readString(exported)
        assertTrue(text.contains("[FUJI-PROFILER SUMMARY]"), text)
        assertTrue(text.contains("Real-Time Ratio (RTR): 1.0000x"), text)
        assertTrue(text.contains("0xFFF3C000"), text)
        assertTrue(text.contains("soc-timer/soc-dma"), text)
        assertEquals(1, logged.size)
        profiler.close()
    }

    @Test
    fun startStopLifecycleCleansUpDaemonThreadWithZeroLeak() {
        val telemetry = FirmwareTelemetry()
        val sampledBy = LinkedBlockingQueue<Thread>()
        val owner = Thread.currentThread()
        AsyncPerfProfiler(telemetry, ownerThreadProvider = {
            sampledBy.offer(Thread.currentThread())
            owner
        }).use { profiler ->
            assertEquals(true, profiler.start(10L)["active"])
            val firstWorker = assertNotNull(sampledBy.poll(2, TimeUnit.SECONDS), "First worker did not sample")
            assertTrue(profiler.isRunning())
            assertTrue(telemetry.perfProfilingEnabled)

            // Restart a live sampler. Its old worker must finish before the new counters are installed.
            profiler.start(15L)
            assertFalse(firstWorker.isAlive, "Restart left the previous sampler alive")
            var secondWorker = sampledBy.poll(2, TimeUnit.SECONDS)
            while (secondWorker === firstWorker) secondWorker = sampledBy.poll(2, TimeUnit.SECONDS)
            assertNotNull(secondWorker, "Restarted worker did not sample")
            val stopped = profiler.stop()
            assertEquals(false, stopped["active"])
            assertFalse(secondWorker.isAlive)
            assertFalse(profiler.isRunning())
            assertFalse(telemetry.perfProfilingEnabled)
            assertTrue((stopped["totalSamples"] as Number).toLong() >= 1L)
        }
    }

    @Test
    fun concurrentStartsAndStopsRetireAllSamplingThreads() {
        val telemetry = FirmwareTelemetry()
        val sampledBy = LinkedBlockingQueue<Thread>()
        val owner = Thread.currentThread()
        AsyncPerfProfiler(telemetry, ownerThreadProvider = {
            sampledBy.offer(Thread.currentThread())
            owner
        }).use { profiler ->
            val ready = CountDownLatch(3)
            val start = CountDownLatch(1)
            Executors.newFixedThreadPool(3).use { pool ->
                val actions = List(3) { id ->
                    pool.submit {
                        ready.countDown()
                        start.await()
                        repeat(3) {
                            profiler.start(5L)
                            if (id == 0) profiler.stop()
                        }
                    }
                }
                val allReady = ready.await(2, TimeUnit.SECONDS)
                start.countDown()
                assertTrue(allReady)
                actions.forEach { it.get(5, TimeUnit.SECONDS) }
            }
            profiler.start(5L)
            val observed = assertNotNull(sampledBy.poll(2, TimeUnit.SECONDS))
            profiler.stop()
            assertFalse(observed.isAlive)
            assertTrue(sampledBy.none { it.isAlive })
            assertFalse(telemetry.perfProfilingEnabled)
        }
    }

    @Test
    fun controlServerExposesProfilerStartStopAndJsonTextReports() {
        val telemetry = FirmwareTelemetry()
        telemetry.markSessionStarted()
        telemetry.currentPc = 0x00040100L
        AsyncPerfProfiler(
            telemetry = telemetry,
            ownerThreadProvider = { Thread.currentThread() },
            defaultSampleIntervalMs = 10L,
        ).use { profiler ->
            ControlServer(StubControlClient(), 0, profiler = profiler).use { server ->
                val base = "http://127.0.0.1:${server.address.port}"
                val http = HttpClient.newHttpClient()

                val startResp = http.send(
                    HttpRequest.newBuilder(URI.create("$base/api/profiler/start?intervalMs=10"))
                        .POST(HttpRequest.BodyPublishers.noBody())
                        .build(),
                    HttpResponse.BodyHandlers.ofString(),
                )
                assertEquals(200, startResp.statusCode(), startResp.body())
                val startParsed = Formats.json.readValue(startResp.body(), Map::class.java)
                assertEquals(true, startParsed["active"], startResp.body())
                assertEquals(10, (startParsed["sampleIntervalMs"] as Number).toInt())
                assertTrue(telemetry.perfProfilingEnabled)

                Thread.sleep(45L)
                telemetry.attempts = 5_000_000L
                telemetry.virtualTick = 5_000_000L
                telemetry.recordMmioAccess(0xFFF3C348L, false, 1500L)

                val reportJsonResp = http.send(
                    HttpRequest.newBuilder(URI.create("$base/api/profiler/report")).GET().build(),
                    HttpResponse.BodyHandlers.ofString(),
                )
                assertEquals(200, reportJsonResp.statusCode())
                val parsed = Formats.json.readValue(reportJsonResp.body(), Map::class.java)
                assertEquals(true, parsed["active"])
                assertTrue((parsed["totalSamples"] as Number).toLong() >= 1L)

                val reportTextResp = http.send(
                    HttpRequest.newBuilder(URI.create("$base/api/profiler/report?format=text")).GET().build(),
                    HttpResponse.BodyHandlers.ofString(),
                )
                assertEquals(200, reportTextResp.statusCode())
                assertTrue(reportTextResp.headers().firstValue("Content-Type").orElse("").startsWith("text/plain"))
                assertTrue(reportTextResp.body().contains("[FUJI-PROFILER SUMMARY]"), reportTextResp.body())

                val stopResp = http.send(
                    HttpRequest.newBuilder(URI.create("$base/api/profiler/stop"))
                        .POST(HttpRequest.BodyPublishers.noBody())
                        .build(),
                    HttpResponse.BodyHandlers.ofString(),
                )
                assertEquals(200, stopResp.statusCode())
                val stopParsed = Formats.json.readValue(stopResp.body(), Map::class.java)
                assertEquals(false, stopParsed["active"], stopResp.body())
                assertFalse(telemetry.perfProfilingEnabled)
            }
        }
    }

    @Test
    fun speedStatsComputesTrueMaxAchievableCeilingAcrossPacedThrottledOverclockedAndUncappedModes() {
        val clock = AtomicLong(1_000_000_000L)
        val telemetry = FirmwareTelemetry()
        telemetry.markSessionStarted(clock.get())
        val pacer = RealTimePacer(
            ticksPerRealSecond = 54_000_000.0,
            targetRatio = 1.0,
            minSleepNanos = 1_000_000L,
            spinTailNanos = 0L,
            nanoClock = clock::get,
            parker = { ns -> clock.addAndGet(ns) },
            spinWaitEnabled = false,
        )
        AsyncPerfProfiler(
            telemetry = telemetry,
            clockNanos = clock::get,
            pacerProvider = { pacer },
        ).use { profiler ->
            pacer.reanchor(0L)
            profiler.resetSpeedWindow(clock.get())

            // 1. Paced at 1.0x with 50% host CPU busy (500ms work + 500ms pacer sleep -> 1.00x actual, 2.00x max ceiling)
            clock.addAndGet(500_000_000L)
            telemetry.virtualTick = 54_000_000L
            telemetry.attempts = 30_000_000L
            assertEquals(500_000_000L, pacer.pace(telemetry.virtualTick))
            val s1 = profiler.speedStats(clock.get())
            assertEquals(1.0, (s1["actualSpeed"] as Number).toDouble(), 0.02)
            assertEquals(2.0, (s1["maxAchievableSpeed"] as Number).toDouble(), 0.05)
            assertEquals(50.0, (s1["headroomPercent"] as Number).toDouble(), 1.0)
            assertEquals("REALTIME_LOCKED", s1["realtimeStatus"])

            // 2. Paced at 0.5x with 75% sleep (250ms work + 750ms sleep for 27M ticks -> 0.50x actual, 2.00x max ceiling!)
            pacer.configureSpeed(targetSpeed = 0.5, uncapped = false)
            pacer.reanchor(telemetry.virtualTick)
            profiler.resetSpeedWindow(clock.get())
            clock.addAndGet(250_000_000L)
            telemetry.virtualTick += 27_000_000L
            telemetry.attempts += 15_000_000L
            assertEquals(750_000_000L, pacer.pace(telemetry.virtualTick))
            val sHalf = profiler.speedStats(clock.get())
            assertEquals(0.5, (sHalf["actualSpeed"] as Number).toDouble(), 0.02)
            assertEquals(2.0, (sHalf["maxAchievableSpeed"] as Number).toDouble(), 0.05)
            assertEquals(75.0, (sHalf["headroomPercent"] as Number).toDouble(), 1.0)
            assertEquals("REALTIME_LOCKED", sHalf["realtimeStatus"])

            // 3. Throttled below 1.0x target (CPU bound at 0.50x, 0ms sleep -> actual=0.50x, maxAchievable=0.50x)
            pacer.configureSpeed(targetSpeed = 1.0, uncapped = false)
            pacer.reanchor(telemetry.virtualTick)
            profiler.resetSpeedWindow(clock.get())
            clock.addAndGet(1_000_000_000L)
            telemetry.virtualTick += 27_000_000L
            assertEquals(0L, pacer.pace(telemetry.virtualTick))
            val sThrottled = profiler.speedStats(clock.get())
            assertEquals(0.5, (sThrottled["actualSpeed"] as Number).toDouble(), 0.02)
            assertEquals(0.5, (sThrottled["maxAchievableSpeed"] as Number).toDouble(), 0.02)
            assertEquals("THROTTLED_BELOW_TARGET", sThrottled["realtimeStatus"])

            // 4. Overclocked at 2.0x target with headroom (300ms work + 200ms sleep for 54M ticks -> 2.00x actual, 3.33x ceiling)
            pacer.configureSpeed(targetSpeed = 2.0, uncapped = false)
            pacer.reanchor(telemetry.virtualTick)
            profiler.resetSpeedWindow(clock.get())
            clock.addAndGet(300_000_000L)
            telemetry.virtualTick += 54_000_000L
            assertEquals(200_000_000L, pacer.pace(telemetry.virtualTick))
            val sOver = profiler.speedStats(clock.get())
            assertEquals(2.0, (sOver["actualSpeed"] as Number).toDouble(), 0.03)
            assertEquals(3.333, (sOver["maxAchievableSpeed"] as Number).toDouble(), 0.08)
            assertEquals("OVERCLOCKED", sOver["realtimeStatus"])

            // 5. Uncapped full-speed mode running at 1.80x
            pacer.configureSpeed(uncapped = true)
            profiler.resetSpeedWindow(clock.get())
            clock.addAndGet(1_000_000_000L)
            telemetry.virtualTick += (54_000_000L * 1.8).toLong()
            val sUncapped = profiler.speedStats(clock.get())
            assertEquals(1.8, (sUncapped["actualSpeed"] as Number).toDouble(), 0.03)
            assertEquals(1.8, (sUncapped["maxAchievableSpeed"] as Number).toDouble(), 0.03)
            assertEquals("UNCAPPED", sUncapped["realtimeStatus"])
            @Suppress("UNCHECKED_CAST")
            val history = sUncapped["history"] as List<Map<String, Any?>>
            assertTrue(history.isNotEmpty(), "Expected rolling speed history entries")
        }
        pacer.close()
    }

    @Test
    fun controlServerExposesSpeedControlAndProfilerResetEndpoints() {
        val telemetry = FirmwareTelemetry()
        telemetry.markSessionStarted()
        val pacer = RealTimePacer(ticksPerRealSecond = 54_000_000.0, targetRatio = 1.0)
        AsyncPerfProfiler(
            telemetry = telemetry,
            defaultSampleIntervalMs = 10L,
            pacerProvider = { pacer },
        ).use { profiler ->
            ControlServer(
                StubControlClient(),
                0,
                profiler = profiler,
                speedStatus = { profiler.speedStats() },
                speedUpdate = { body ->
                    if (body["reset"] == true) {
                        pacer.configureSpeed(targetSpeed = 1.0, uncapped = false)
                    } else {
                        val spd = ((body["targetSpeed"] ?: body["speed"] ?: body["targetRatio"]) as? Number)?.toDouble()
                        pacer.configureSpeed(targetSpeed = spd, uncapped = body["uncapped"] as? Boolean)
                    }
                    profiler.speedStats()
                },
            ).use { server ->
                val base = "http://127.0.0.1:${server.address.port}"
                val http = HttpClient.newHttpClient()

                val getResp = http.send(
                    HttpRequest.newBuilder(URI.create("$base/api/speed")).GET().build(),
                    HttpResponse.BodyHandlers.ofString(),
                )
                assertEquals(200, getResp.statusCode(), getResp.body())
                val initial = Formats.json.readValue(getResp.body(), Map::class.java)
                assertEquals(1.0, (initial["targetSpeed"] as Number).toDouble(), 1e-6)
                assertEquals(false, initial["uncapped"])

                val postSpeed = http.send(
                    HttpRequest.newBuilder(URI.create("$base/api/speed"))
                        .header("Content-Type", "application/json")
                        .POST(HttpRequest.BodyPublishers.ofString("""{"targetSpeed":1.5,"uncapped":false}"""))
                        .build(),
                    HttpResponse.BodyHandlers.ofString(),
                )
                assertEquals(200, postSpeed.statusCode(), postSpeed.body())
                val updated = Formats.json.readValue(postSpeed.body(), Map::class.java)
                assertEquals(1.5, (updated["targetSpeed"] as Number).toDouble(), 1e-6)
                assertEquals(false, updated["uncapped"])

                val postUncapped = http.send(
                    HttpRequest.newBuilder(URI.create("$base/api/speed"))
                        .header("Content-Type", "application/json")
                        .POST(HttpRequest.BodyPublishers.ofString("""{"uncapped":true}"""))
                        .build(),
                    HttpResponse.BodyHandlers.ofString(),
                )
                assertEquals(200, postUncapped.statusCode(), postUncapped.body())
                val uncappedBody = Formats.json.readValue(postUncapped.body(), Map::class.java)
                assertEquals(true, uncappedBody["uncapped"])
                assertEquals("UNCAPPED", uncappedBody["realtimeStatus"])

                profiler.sampleOnce()
                assertTrue((profiler.reportMap()["totalSamples"] as Number).toLong() >= 1L)
                val resetResp = http.send(
                    HttpRequest.newBuilder(URI.create("$base/api/profiler/reset"))
                        .header("Content-Type", "application/json")
                        .POST(HttpRequest.BodyPublishers.ofString("{}"))
                        .build(),
                    HttpResponse.BodyHandlers.ofString(),
                )
                assertEquals(200, resetResp.statusCode(), resetResp.body())
                val resetMap = Formats.json.readValue(resetResp.body(), Map::class.java)
                assertEquals(0L, (resetMap["totalSamples"] as Number).toLong())
            }
        }
        pacer.close()
    }

    @Test
    @Suppress("UNCHECKED_CAST")
    fun jitCacheAndFastmemInvalidationMetricsTrackFullSessionAndTimeWindowSlices() {
        val telemetry = FirmwareTelemetry()
        var now = 20_000_000_000L
        var nativeStats = AsyncPerfProfiler.JitCacheStats(
            clearTotal = 10L,
            clearIciallu = 2L,
            clearPtDirty = 1L,
            clearSctlrTlb = 1L,
            clearHostApi = 6L,
            clearXcoreApply = 0L,
            invalidateRangeTotal = 5L,
            fastmemInvalidateAllTotal = 3L,
            fastmemMprotectCalls = 100L,
            fastmemInvalidateNanos = 2_000_000L,
            ptWriteCodeDirtyTotal = 1L,
        )
        val profiler = AsyncPerfProfiler(
            telemetry = telemetry,
            clockNanos = { now },
            jitStatsProvider = { nativeStats },
        )

        // Baseline captured at t=0; pre-existing counts must be subtracted out!
        telemetry.perfProfilingEnabled = true
        profiler.sampleOnce(now)

        // Window bucket 1 (t = 0..1s): 2 ptDirty clears + 500 mprotect + 12.5 ms resync
        now += TimeUnit.SECONDS.toNanos(1L)
        telemetry.virtualTick += 54_000_000L
        nativeStats = nativeStats.copy(
            clearTotal = nativeStats.clearTotal + 2L,
            clearPtDirty = nativeStats.clearPtDirty + 2L,
            fastmemInvalidateAllTotal = nativeStats.fastmemInvalidateAllTotal + 2L,
            fastmemMprotectCalls = nativeStats.fastmemMprotectCalls + 500L,
            fastmemInvalidateNanos = nativeStats.fastmemInvalidateNanos + 12_500_000L,
            ptWriteCodeDirtyTotal = nativeStats.ptWriteCodeDirtyTotal + 2L,
        )
        profiler.sampleOnce(now)

        // Window bucket 2 (t = 1..2s): 0 full clears, only 3 local range invalidations!
        now += TimeUnit.SECONDS.toNanos(1L)
        telemetry.virtualTick += 54_000_000L
        nativeStats = nativeStats.copy(
            invalidateRangeTotal = nativeStats.invalidateRangeTotal + 3L,
            fastmemMprotectCalls = nativeStats.fastmemMprotectCalls + 4L,
            fastmemInvalidateNanos = nativeStats.fastmemInvalidateNanos + 250_000L,
        )
        profiler.sampleOnce(now)

        // Full session report must include BOTH buckets (2 clears, 3 rangeInval, 504 mprotect, 12.75 ms)
        val allReport = profiler.reportMap(AsyncPerfProfiler.WindowSpec.All)
        val allJit = allReport["jitCacheMetrics"] as Map<String, Any?>
        assertEquals(true, allJit["supported"])
        assertEquals(2L, allJit["clearTotal"])
        assertEquals(3L, allJit["invalidateRangeTotal"])
        assertEquals(2L, allJit["fastmemInvalidateAllTotal"])
        assertEquals(504L, allJit["fastmemMprotectCalls"])
        assertEquals(12.75, (allJit["fastmemInvalidateMs"] as Number).toDouble(), 1e-3)
        assertEquals(2L, allJit["ptWriteCodeDirtyTotal"])
        val allByReason = allJit["clearByReason"] as Map<String, Any?>
        assertEquals(2L, allByReason["ptDirty"])
        assertEquals(0L, allByReason["iciallu"])

        // Trailing 1-second window must isolate ONLY bucket 2 (0 clears, 3 rangeInval, 4 mprotect, 0.25 ms)!
        val last1s = profiler.reportMap(AsyncPerfProfiler.WindowSpec.LastSeconds(1))
        val last1sJit = last1s["jitCacheMetrics"] as Map<String, Any?>
        assertEquals(true, last1sJit["supported"])
        assertEquals(0L, last1sJit["clearTotal"])
        assertEquals(3L, last1sJit["invalidateRangeTotal"])
        assertEquals(0L, last1sJit["fastmemInvalidateAllTotal"])
        assertEquals(4L, last1sJit["fastmemMprotectCalls"])
        assertEquals(0.25, (last1sJit["fastmemInvalidateMs"] as Number).toDouble(), 1e-3)
        assertEquals(0L, last1sJit["ptWriteCodeDirtyTotal"])

        // Text and HTML reports must render the JIT Cache & Fastmem telemetry cleanly
        val txt = profiler.formatTextReport()
        assertTrue(txt.contains("JIT Cache: clears=2"), txt)
        assertTrue(txt.contains("mprotect=504"), txt)
        val html = profiler.renderHtmlReport()
        assertTrue(html.contains("jitCacheCard"), "HTML report must include JIT Cache & Fastmem card")
        assertTrue(html.contains("jitCacheMetrics"), "HTML report JSON must embed jitCacheMetrics")
        assertTrue(html.contains("GFX100S EMULATOR PROFILER"), "HTML report must render Neo-Swiss masthead")
        assertTrue(html.contains("Interactive JVM Call Tree"), "HTML report must render Band 5 Interactive JVM Call Tree")
        profiler.close()
    }
}
