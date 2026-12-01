package com.github.nyabanban.fuji.emulator.desktop

import com.github.nyabanban.fuji.emulator.desktop.i18n.I18n
import com.github.nyabanban.fuji.emulator.desktop.panels.EmulationSpeedViewState
import org.junit.jupiter.api.AfterEach
import org.junit.jupiter.api.Test
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertTrue

class EmulationSpeedPanelTest {
    @AfterEach
    fun resetLocale() {
        I18n.resetToDefault()
    }

    @Test
    fun viewStateParsesSpeedCeilingBreakdownAndHotspotsCleanly() {
        val snapshot = mapOf(
            "speed" to mapOf(
                "actualSpeed" to 1.0,
                "maxAchievableSpeed" to 1.65,
                "targetSpeed" to 1.0,
                "uncapped" to false,
                "pacerAvailable" to true,
                "headroomPercent" to 39.4,
                "busyPercent" to 60.6,
                "effectiveMips" to 38.5,
                "virtualTicksPerSec" to 54_000_000L,
                "resyncCount" to 2L,
                "realtimeStatus" to "REALTIME_LOCKED",
                "paused" to false,
                "sessionRunning" to true,
                "pipelineBreakdown" to mapOf(
                    "cpuPct" to 22.0,
                    "ispPct" to 18.5,
                    "vpuPct" to 8.0,
                    "scalerPct" to 4.1,
                    "renderPct" to 5.0,
                    "mmioPct" to 3.0,
                    "pacerSleepPct" to 39.4,
                ),
                "history" to listOf(
                    mapOf("actualSpeed" to 0.99, "maxAchievableSpeed" to 1.62, "targetSpeed" to 1.0, "uncapped" to false),
                    mapOf("actualSpeed" to 1.00, "maxAchievableSpeed" to 1.65, "targetSpeed" to 1.0, "uncapped" to false),
                ),
            ),
            "profiler" to mapOf(
                "active" to true,
                "sampleIntervalMs" to 20L,
                "totalSamples" to 140L,
                "topHostSelfFrames" to listOf(
                    mapOf("frame" to "isp.LiveViewDmaEngine.renderSlot", "samples" to 42L, "pct" to 30.0),
                ),
                "topMmioPages" to listOf(
                    mapOf("pageBaseHex" to "0xFFF73000", "device" to "soc-isp", "totalHits" to 920L, "pctOfMmio" to 44.5),
                ),
            ),
        )

        val state = EmulationSpeedViewState.fromSnapshot(snapshot)
        assertEquals(1.0, state.actualSpeed, 1e-6)
        assertEquals(1.65, state.maxAchievableSpeed, 1e-6)
        assertEquals("1.00x", EmulationSpeedViewState.formatMultiplier(state.actualSpeed))
        assertEquals("1.65x", EmulationSpeedViewState.formatMultiplier(state.maxAchievableSpeed))
        assertEquals("165%", EmulationSpeedViewState.formatPercent(state.maxAchievableSpeed))
        assertEquals(2, EmulationSpeedViewState.matchPresetIndex(1.0, uncapped = false))
        assertEquals(6, EmulationSpeedViewState.matchPresetIndex(1.0, uncapped = true))
        assertEquals(-1, EmulationSpeedViewState.matchPresetIndex(1.35, uncapped = false))
        assertTrue(state.profilerActive)
        assertEquals(140L, state.totalSamples)
        assertEquals(18.5, state.ispPct, 1e-6)
        assertEquals(39.4, state.pacerSleepPct, 1e-6)
        assertEquals(2, state.history.size)
        assertEquals(2, state.hotspotLines.size)
        assertTrue(state.hotspotLines[0].contains("isp.LiveViewDmaEngine.renderSlot"))
        assertTrue(state.hotspotLines[1].contains("0xFFF73000"))

        I18n.setLocale("zh_CN")
        assertEquals("时钟与性能", I18n.t("app.tab.speed"))
        assertEquals("当前可达到的最大模拟速度", I18n.t("speed.kpi.max.title"))
        I18n.setLocale("en")
        assertEquals("Clock & Perf", I18n.t("app.tab.speed"))
        assertEquals("Max Achievable Speed", I18n.t("speed.kpi.max.title"))
        assertTrue(I18n.t("speed.trend.legend").contains("Max Achievable Ceiling"))
        assertTrue(I18n.t("speed.profiler.open_web").contains("Web"))
        assertTrue(I18n.t("speed.profiler.export_html").contains("HTML"))
    }

    @Test
    fun viewStateParsesTier0StageTooltipsIspBackendAndTier1SliceDiagnostics() {
        val snapshot = mapOf(
            "speed" to mapOf(
                "actualSpeed" to 0.727,
                "maxAchievableSpeed" to 0.727,
                "targetSpeed" to 1.0,
                "uncapped" to true,
                "ispBackend" to "CPU_SIMD",
                "pipelineBreakdown" to mapOf(
                    "source" to "tier0_probes",
                    "ispBackend" to "CPU_SIMD",
                    "cpuPct" to 58.5,
                    "ispPct" to 10.2,
                    "vpuPct" to 6.0,
                    "scalerPct" to 3.5,
                    "renderPct" to 4.0,
                    "ioAudioPct" to 1.8,
                    "mmioPct" to 16.0,
                    "pacerSleepPct" to 0.0,
                    "stages" to listOf(
                        mapOf("id" to "ISP_CMOS", "pct" to 10.2, "msPerSec" to 102.0, "callsPerSec" to 60.0, "avgMicros" to 1700.0, "maxMicros" to 2400.0),
                    ),
                ),
            ),
            "profiler" to mapOf(
                "active" to true,
                "sampleStacks" to false,
                "ispBackend" to "CPU_SIMD",
                "sliceDiagnostics" to mapOf(
                    "avgBudget" to 15976.0,
                    "exitReasons" to listOf(mapOf("reason" to "QUANTUM", "count" to 44856L, "pct" to 70.5)),
                    "topCapDevices" to listOf(mapOf("device" to "components.spi.SpiFactory", "count" to 19661L, "pct" to 62.0)),
                ),
            ),
        )
        val state = EmulationSpeedViewState.fromSnapshot(snapshot)
        assertEquals("CPU_SIMD", state.ispBackend)
        assertFalse(state.sampleStacks)
        assertEquals(1.8, state.ioAudioPct, 1e-6)
        assertTrue(state.stageTooltips["ISP_CMOS"].orEmpty().contains("102.0 ms/s"))
        assertTrue(state.hotspotLines.any { it.contains("[SLICE]") && it.contains("QUANTUM=70.5%") })
        assertTrue(state.hotspotLines.any { it.contains("[CAP <8k]") && it.contains("SpiFactory") })
    }

    @Test
    fun sampleStacksToggleRemainsEnabledWhileProfilerActiveAndHotToggles() {
        val repoRoot = java.nio.file.Path.of(System.getProperty("componentProjectRoot"))
        val src = java.nio.file.Files.readString(
            repoRoot.resolve("desktop/src/main/kotlin/com/github/nyabanban/fuji/emulator/desktop/panels/EmulationSpeedPanel.kt"),
        )
        assertFalse(
            src.contains("sampleStacksCheck.isDisable = state.profilerActive"),
            "Right-panel JVM Call Tree checkbox must remain enabled while profiler is running",
        )
        assertTrue(
            src.contains("sampleStacksCheck.isDisable = false"),
            "Right-panel JVM Call Tree checkbox must explicitly stay enabled",
        )
        assertTrue(
            src.contains("latestState?.profilerActive == true") && src.contains("onProfilerStart(interval, selected)"),
            "Toggling sampleStacksCheck while profiler is active must live-toggle Tier 2 stack sampling",
        )
    }
}
