package com.github.nyabanban.fuji.emulator.desktop.panels

import com.github.nyabanban.fuji.emulator.desktop.i18n.I18n
import com.github.nyabanban.fuji.emulator.runtime.AsyncPerfProfiler
import javafx.beans.value.ChangeListener
import javafx.geometry.Insets
import javafx.geometry.Pos
import javafx.scene.canvas.Canvas
import javafx.scene.control.Button
import javafx.scene.control.CheckBox
import javafx.scene.control.ComboBox
import javafx.scene.control.Label
import javafx.scene.control.ProgressBar
import javafx.scene.control.Slider
import javafx.scene.control.TextArea
import javafx.scene.control.ToggleButton
import javafx.scene.control.Tooltip
import javafx.scene.layout.ColumnConstraints
import javafx.scene.layout.FlowPane
import javafx.scene.layout.GridPane
import javafx.scene.layout.HBox
import javafx.scene.layout.Priority
import javafx.scene.layout.Region
import javafx.scene.layout.StackPane
import javafx.scene.layout.VBox
import javafx.scene.paint.Color
import java.util.Locale
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.roundToInt

/**
 * Pure immutable view-model parsed from `EmulatorRuntime.speedAndProfilerSnapshot()`.
 * Kept independent of JavaFX toolkit initialization so unit tests can verify KPI formatting,
 * ceiling/headroom display logic, preset matching, and pipeline breakdown calculations headlessly.
 */
data class EmulationSpeedViewState(
    val actualSpeed: Double,
    val maxAchievableSpeed: Double,
    val targetSpeed: Double,
    val uncapped: Boolean,
    val pacerAvailable: Boolean,
    val headroomPercent: Double,
    val busyPercent: Double,
    val effectiveMips: Double,
    val virtualTicksPerSec: Long,
    val resyncCount: Long,
    val realtimeStatus: String,
    val paused: Boolean,
    val sessionRunning: Boolean,
    val profilerActive: Boolean,
    val sampleIntervalMs: Long,
    val sampleStacks: Boolean = true,
    val totalSamples: Long,
    val ispBackend: String = "NONE",
    val cpuPct: Double,
    val ispPct: Double,
    val vpuPct: Double,
    val scalerPct: Double,
    val renderPct: Double,
    val ioAudioPct: Double = 0.0,
    val mmioPct: Double,
    val pacerSleepPct: Double,
    val stageTooltips: Map<String, String> = emptyMap(),
    val history: List<TrendPoint>,
    val hotspotLines: List<String>,
) {
    data class TrendPoint(
        val actualSpeed: Double,
        val maxAchievableSpeed: Double,
        val targetSpeed: Double,
        val uncapped: Boolean,
    )

    companion object {
        val SPEED_PRESETS: List<Double> = listOf(0.25, 0.5, 1.0, 1.5, 2.0, 4.0)
        val INTERVAL_OPTIONS_MS: List<Long> = listOf(5L, 10L, 20L, 50L)
        const val SLIDER_MIN: Double = 0.10
        const val SLIDER_MAX: Double = 4.00

        fun formatMultiplier(value: Double): String =
            String.format(Locale.ROOT, "%.2fx", value.coerceAtLeast(0.0))

        fun formatPercent(multiplier: Double): String =
            String.format(Locale.ROOT, "%.0f%%", (multiplier * 100.0).coerceAtLeast(0.0))

        fun formatSharePct(pct: Double): String =
            String.format(Locale.ROOT, "%4.1f%%", pct.coerceIn(0.0, 100.0))

        fun matchPresetIndex(targetSpeed: Double, uncapped: Boolean): Int {
            if (uncapped) return SPEED_PRESETS.size // Max preset button index
            for (i in SPEED_PRESETS.indices) {
                if (abs(SPEED_PRESETS[i] - targetSpeed) <= 0.015) return i
            }
            return -1
        }

        @Suppress("UNCHECKED_CAST")
        fun fromSnapshot(snapshot: Map<String, Any?>): EmulationSpeedViewState {
            val speed = (snapshot["speed"] as? Map<String, Any?>) ?: snapshot
            val profiler = (snapshot["profiler"] as? Map<String, Any?>).orEmpty()
            val breakdown = (speed["pipelineBreakdown"] as? Map<String, Any?>)
                ?: (profiler["pipelineBreakdown"] as? Map<String, Any?>)
                ?: emptyMap()
            val rawHistory = (speed["history"] as? List<Map<String, Any?>>).orEmpty()
            val history = rawHistory.map { row ->
                TrendPoint(
                    actualSpeed = (row["actualSpeed"] as? Number)?.toDouble() ?: 0.0,
                    maxAchievableSpeed = (row["maxAchievableSpeed"] as? Number)?.toDouble() ?: 0.0,
                    targetSpeed = (row["targetSpeed"] as? Number)?.toDouble() ?: 1.0,
                    uncapped = row["uncapped"] == true,
                )
            }
            val topFrames = (profiler["topHostSelfFrames"] as? List<Map<String, Any?>>).orEmpty()
            val topMmio = (profiler["topMmioPages"] as? List<Map<String, Any?>>).orEmpty()
            val sliceDiag = (profiler["sliceDiagnostics"] as? Map<String, Any?>).orEmpty()
            val topCaps = (sliceDiag["topCapDevices"] as? List<Map<String, Any?>>).orEmpty()
            val exitReasons = (sliceDiag["exitReasons"] as? List<Map<String, Any?>>).orEmpty()
            val hotspots = ArrayList<String>(16)
            if (exitReasons.isNotEmpty()) {
                val exitSummary = exitReasons.take(4).joinToString("  ") { row ->
                    val r = row["reason"]?.toString().orEmpty()
                    val p = (row["pct"] as? Number)?.toDouble() ?: 0.0
                    String.format(Locale.ROOT, "%s=%.1f%%", r, p)
                }
                val avgB = (sliceDiag["avgBudget"] as? Number)?.toDouble() ?: 0.0
                hotspots += String.format(Locale.ROOT, "[SLICE] avgBudget=%.0f  %s", avgB, exitSummary)
            }
            for (row in topCaps.take(3)) {
                val pct = (row["pct"] as? Number)?.toDouble() ?: 0.0
                val dev = row["device"]?.toString().orEmpty()
                val cnt = (row["count"] as? Number)?.toLong() ?: 0L
                if (dev.isNotEmpty()) {
                    hotspots += String.format(Locale.ROOT, "%5.1f%%  [CAP <8k] %s (%d)", pct, dev, cnt)
                }
            }
            for (row in topFrames.take(5)) {
                val pct = (row["pct"] as? Number)?.toDouble() ?: 0.0
                val frame = row["frame"]?.toString().orEmpty()
                if (frame.isNotEmpty()) {
                    hotspots += String.format(Locale.ROOT, "%5.1f%%  [CPU/Host] %s", pct, frame)
                }
            }
            for (row in topMmio.take(4)) {
                val pct = (row["pctOfMmio"] as? Number)?.toDouble() ?: 0.0
                val hex = row["pageBaseHex"]?.toString().orEmpty()
                val dev = row["device"]?.toString().orEmpty()
                val hits = (row["totalHits"] as? Number)?.toLong() ?: 0L
                if (hex.isNotEmpty()) {
                    hotspots += String.format(Locale.ROOT, "%5.1f%%  [MMIO %s] %s (%d)", pct, hex, dev, hits)
                }
            }
            val rawStages = (breakdown["stages"] as? List<Map<String, Any?>>).orEmpty()
            val stageTooltips = LinkedHashMap<String, String>(rawStages.size)
            for (row in rawStages) {
                val id = row["id"]?.toString().orEmpty()
                if (id.isNotEmpty()) {
                    val msPerSec = (row["msPerSec"] as? Number)?.toDouble() ?: 0.0
                    val hz = (row["callsPerSec"] as? Number)?.toDouble() ?: 0.0
                    val avgUs = (row["avgMicros"] as? Number)?.toDouble() ?: 0.0
                    val maxUs = (row["maxMicros"] as? Number)?.toDouble() ?: 0.0
                    stageTooltips[id] = String.format(
                        Locale.ROOT,
                        "%s: %.1f ms/s | %.1f Hz | avg %.1f us | max %.1f us",
                        id, msPerSec, hz, avgUs, maxUs,
                    )
                }
            }
            val ispBackend = (profiler["ispBackend"] as? String)
                ?: (breakdown["ispBackend"] as? String)
                ?: (speed["ispBackend"] as? String)
                ?: "NONE"
            return EmulationSpeedViewState(
                actualSpeed = (speed["actualSpeed"] as? Number)?.toDouble() ?: 0.0,
                maxAchievableSpeed = (speed["maxAchievableSpeed"] as? Number)?.toDouble() ?: 0.0,
                targetSpeed = (speed["targetSpeed"] as? Number)?.toDouble() ?: 1.0,
                uncapped = speed["uncapped"] == true,
                pacerAvailable = speed["pacerAvailable"] != false,
                headroomPercent = (speed["headroomPercent"] as? Number)?.toDouble() ?: 0.0,
                busyPercent = (speed["busyPercent"] as? Number)?.toDouble() ?: 0.0,
                effectiveMips = (speed["effectiveMips"] as? Number)?.toDouble() ?: 0.0,
                virtualTicksPerSec = (speed["virtualTicksPerSec"] as? Number)?.toLong() ?: 0L,
                resyncCount = (speed["resyncCount"] as? Number)?.toLong() ?: 0L,
                realtimeStatus = speed["realtimeStatus"]?.toString() ?: AsyncPerfProfiler.RealtimeStatus.REALTIME_LOCKED.name,
                paused = speed["paused"] == true,
                sessionRunning = speed["sessionRunning"] == true,
                profilerActive = (profiler["active"] as? Boolean) ?: (speed["profilerActive"] == true),
                sampleIntervalMs = (profiler["sampleIntervalMs"] as? Number)?.toLong()
                    ?: AsyncPerfProfiler.DEFAULT_SAMPLE_INTERVAL_MS,
                sampleStacks = (profiler["sampleStacks"] as? Boolean)
                    ?: (speed["sampleStacks"] as? Boolean)
                    ?: true,
                totalSamples = (profiler["totalSamples"] as? Number)?.toLong() ?: 0L,
                ispBackend = ispBackend,
                cpuPct = (breakdown["cpuPct"] as? Number)?.toDouble() ?: 0.0,
                ispPct = (breakdown["ispPct"] as? Number)?.toDouble() ?: 0.0,
                vpuPct = (breakdown["vpuPct"] as? Number)?.toDouble() ?: 0.0,
                scalerPct = (breakdown["scalerPct"] as? Number)?.toDouble() ?: 0.0,
                renderPct = (breakdown["renderPct"] as? Number)?.toDouble() ?: 0.0,
                ioAudioPct = (breakdown["ioAudioPct"] as? Number)?.toDouble() ?: 0.0,
                mmioPct = (breakdown["mmioPct"] as? Number)?.toDouble() ?: 0.0,
                pacerSleepPct = (breakdown["pacerSleepPct"] as? Number)?.toDouble() ?: 0.0,
                stageTooltips = stageTooltips,
                history = history,
                hotspotLines = hotspots,
            )
        }
    }
}

/**
 * Studio sidebar module for live Emulation Speed Telemetry, Max Achievable Ceiling display,
 * dynamic Speed Tuning (`0.10x..4.0x` + Uncapped Max), and refactored Pipeline & Hotspot Profiler.
 */
class EmulationSpeedPanel(
    private val onApplySpeed: (targetSpeed: Double?, uncapped: Boolean?, reset: Boolean) -> Unit,
    private val onProfilerStart: (intervalMs: Long, sampleStacks: Boolean) -> Unit,
    private val onProfilerStop: () -> Unit,
    private val onProfilerReset: () -> Unit,
    private val onOpenWebReport: () -> Unit = {},
    private val onExportHtmlReport: () -> Unit = {},
    private val epochMsProvider: () -> Long = System::currentTimeMillis,
    private val onWindowChanged: (AsyncPerfProfiler.WindowSpec) -> Unit = {},
) {
    private var syncingUi = false
    private var latestState: EmulationSpeedViewState? = null

    @Volatile
    var activeWindowSpec: AsyncPerfProfiler.WindowSpec = AsyncPerfProfiler.WindowSpec.ALL
        private set

    private val statusBadge = Label().apply {
        id = "speed-realtime-status-badge"
        styleClass += "speed-status-badge"
    }

    private val actualTitleLabel = Label().apply { styleClass += "studio-table-head" }
    private val actualValueLabel = Label("0.00x").apply {
        id = "speed-actual-value"
        styleClass += "speed-kpi-value"
    }
    private val actualSubLabel = Label("0%").apply {
        id = "speed-actual-sub"
        styleClass += "studio-hint-text"
        isWrapText = true
    }

    private val maxTitleLabel = Label().apply { styleClass += "studio-table-head" }
    private val maxValueLabel = Label("0.00x").apply {
        id = "speed-max-achievable-value"
        styleClass += listOf("speed-kpi-value", "speed-kpi-ceiling")
    }
    private val maxSubLabel = Label("0%").apply {
        id = "speed-max-achievable-sub"
        styleClass += "studio-hint-text"
        isWrapText = true
    }

    private val telemetrySummaryLabel = Label().apply {
        id = "speed-telemetry-summary"
        styleClass += "studio-telemetry-val"
        isWrapText = true
    }

    private val trendCanvas = Canvas(316.0, 68.0).apply {
        id = "speed-trend-canvas"
    }
    private val trendCanvasHost = StackPane(trendCanvas).apply {
        styleClass += "speed-trend-frame"
        minHeight = 70.0
        prefHeight = 70.0
        maxWidth = Double.MAX_VALUE
        widthProperty().addListener { _, _, nextW ->
            val w = (nextW.toDouble() - 4.0).coerceIn(180.0, 900.0)
            if (abs(trendCanvas.width - w) > 1.0) {
                trendCanvas.width = w
                redrawTrendChart(latestState?.history.orEmpty())
            }
        }
    }
    private val trendLegendLabel = Label().apply {
        styleClass += "studio-hint-text"
        textProperty().bind(I18n.bind("speed.trend.legend"))
    }

    private val presetButtons: List<ToggleButton> = EmulationSpeedViewState.SPEED_PRESETS.map { mult ->
        val label = if (abs(mult - 1.0) < 1e-6) "1.0x (1:1)" else String.format(Locale.ROOT, "%.2fx", mult).removeSuffix("0x").let {
            if (it.endsWith('.')) "${mult}x" else if (mult == 0.25) "0.25x" else String.format(Locale.ROOT, "%.1fx", mult)
        }
        ToggleButton(label).apply {
            styleClass += "studio-seg-btn"
            minWidth = 46.0
            setOnAction {
                if (syncingUi) return@setOnAction
                isSelected = true
                onApplySpeed(mult, false, false)
            }
        }
    }
    private val maxPresetButton = ToggleButton().apply {
        id = "speed-preset-max-btn"
        styleClass += "studio-seg-btn"
        minWidth = 58.0
        textProperty().bind(I18n.bind("speed.control.preset.max"))
        setOnAction {
            if (syncingUi) return@setOnAction
            isSelected = true
            onApplySpeed(null, true, false)
        }
    }

    private val sliderTitleLabel = Label().apply {
        styleClass += "studio-setting-label"
        textProperty().bind(I18n.bind("speed.control.slider_label"))
    }
    private val sliderReadoutLabel = Label("1.00x (100%)").apply {
        id = "speed-slider-readout"
        styleClass += "studio-telemetry-val"
    }
    private val speedSlider = Slider(
        EmulationSpeedViewState.SLIDER_MIN,
        EmulationSpeedViewState.SLIDER_MAX,
        1.0,
    ).apply {
        id = "speed-multiplier-slider"
        blockIncrement = 0.05
        majorTickUnit = 1.0
        minorTickCount = 3
        isSnapToTicks = false
        maxWidth = Double.MAX_VALUE
        HBox.setHgrow(this, Priority.ALWAYS)
        valueProperty().addListener { _, _, raw ->
            val stepped = ((raw.toDouble() * 20.0).roundToInt() / 20.0)
                .coerceIn(EmulationSpeedViewState.SLIDER_MIN, EmulationSpeedViewState.SLIDER_MAX)
            sliderReadoutLabel.text = "${EmulationSpeedViewState.formatMultiplier(stepped)} (${EmulationSpeedViewState.formatPercent(stepped)})"
            if (!syncingUi && !isValueChanging) {
                onApplySpeed(stepped, false, false)
            }
        }
        valueChangingProperty().addListener { _, wasChanging, changing ->
            if (!syncingUi && wasChanging && !changing) {
                val stepped = ((value * 20.0).roundToInt() / 20.0)
                    .coerceIn(EmulationSpeedViewState.SLIDER_MIN, EmulationSpeedViewState.SLIDER_MAX)
                onApplySpeed(stepped, false, false)
            }
        }
    }

    private val uncappedCheck = CheckBox().apply {
        id = "speed-uncapped-toggle"
        textProperty().bind(I18n.bind("speed.control.uncapped"))
        tooltip = Tooltip().apply { textProperty().bind(I18n.bind("speed.control.uncapped.tooltip")) }
        selectedProperty().addListener { _, _, selected ->
            if (!syncingUi) {
                onApplySpeed(null, selected, false)
            }
        }
    }
    private val resetSpeedButton = Button().apply {
        id = "speed-reset-1x-btn"
        styleClass += "studio-chip-btn"
        textProperty().bind(I18n.bind("speed.control.reset_1x"))
        setOnAction {
            if (!syncingUi) {
                onApplySpeed(1.0, false, true)
            }
        }
    }
    private val controlUnavailableLabel = Label().apply {
        styleClass += "studio-hint-text"
        textProperty().bind(I18n.bind("speed.control.unavailable"))
        isWrapText = true
        isManaged = false
        isVisible = false
    }

    private val ispBackendBadge = Label().apply {
        id = "speed-isp-backend-badge"
        styleClass += "studio-brand-badge"
    }
    private val profilerStateBadge = Label().apply {
        id = "speed-profiler-state-badge"
        styleClass += "studio-brand-badge"
    }
    private val sampleStacksCheck = CheckBox().apply {
        id = "speed-profiler-stacks-toggle"
        isSelected = false // Tier 2 JVM stack sampling OFF by default to avoid safepoint jitter
        textProperty().bind(I18n.bind("speed.profiler.stacks_toggle"))
        tooltip = Tooltip().apply { textProperty().bind(I18n.bind("speed.profiler.stacks_toggle.tooltip")) }
        selectedProperty().addListener { _, _, selected ->
            if (!syncingUi && latestState?.profilerActive == true) {
                val interval = intervalCombo.value
                    ?: latestState?.sampleIntervalMs
                    ?: AsyncPerfProfiler.DEFAULT_SAMPLE_INTERVAL_MS
                onProfilerStart(interval, selected)
            }
        }
    }
    private val profilerStartStopBtn = Button().apply {
        id = "speed-profiler-start-stop-btn"
        setOnAction {
            val active = latestState?.profilerActive == true
            if (active) {
                onProfilerStop()
            } else {
                val interval = intervalCombo.value ?: AsyncPerfProfiler.DEFAULT_SAMPLE_INTERVAL_MS
                onProfilerStart(interval, sampleStacksCheck.isSelected)
            }
        }
    }
    private val profilerResetBtn = Button().apply {
        id = "speed-profiler-reset-btn"
        styleClass += "studio-chip-btn"
        textProperty().bind(I18n.bind("speed.profiler.reset"))
        setOnAction {
            selectWindowSpec(AsyncPerfProfiler.WindowSpec.ALL, notify = false)
            onProfilerReset()
        }
    }
    private val openWebReportBtn = Button().apply {
        id = "speed-profiler-web-btn"
        styleClass += "studio-chip-btn"
        textProperty().bind(I18n.bind("speed.profiler.open_web"))
        setOnAction { onOpenWebReport() }
    }
    private val exportHtmlReportBtn = Button().apply {
        id = "speed-profiler-export-html-btn"
        styleClass += "studio-chip-btn"
        textProperty().bind(I18n.bind("speed.profiler.export_html"))
        setOnAction { onExportHtmlReport() }
    }

    private val windowAllBtn = ToggleButton().apply {
        id = "speed-window-all-btn"
        styleClass += "studio-seg-btn"
        isSelected = true
        minWidth = 34.0
        textProperty().bind(I18n.bind("speed.profiler.window_all"))
        setOnAction { selectWindowSpec(AsyncPerfProfiler.WindowSpec.ALL) }
    }
    private val windowPresetSecs: List<Int> = listOf(5, 15, 30, 60)
    private val windowPresetBtns: List<ToggleButton> = windowPresetSecs.map { sec ->
        ToggleButton("${sec}s").apply {
            styleClass += "studio-seg-btn"
            minWidth = 34.0
            setOnAction { selectWindowSpec(AsyncPerfProfiler.WindowSpec.LastSeconds(sec)) }
        }
    }
    private val markNowWindowBtn = ToggleButton().apply {
        id = "speed-profiler-mark-now-btn"
        styleClass += "studio-seg-btn"
        minWidth = 56.0
        textProperty().bind(I18n.bind("speed.profiler.mark_now"))
        tooltip = Tooltip().apply { textProperty().bind(I18n.bind("speed.profiler.mark_now.tooltip")) }
        setOnAction {
            val t0 = epochMsProvider()
            selectWindowSpec(AsyncPerfProfiler.WindowSpec.SinceEpoch(t0))
        }
    }

    private fun selectWindowSpec(spec: AsyncPerfProfiler.WindowSpec, notify: Boolean = true) {
        activeWindowSpec = spec
        windowAllBtn.isSelected = (spec === AsyncPerfProfiler.WindowSpec.All)
        windowPresetBtns.forEachIndexed { i, btn ->
            btn.isSelected = (spec is AsyncPerfProfiler.WindowSpec.LastSeconds && spec.seconds == windowPresetSecs[i])
        }
        markNowWindowBtn.isSelected = (spec is AsyncPerfProfiler.WindowSpec.SinceEpoch)
        if (notify) {
            onWindowChanged(spec)
        }
    }
    private val intervalCombo = ComboBox<Long>().apply {
        id = "speed-profiler-interval-combo"
        items.setAll(EmulationSpeedViewState.INTERVAL_OPTIONS_MS)
        value = AsyncPerfProfiler.DEFAULT_SAMPLE_INTERVAL_MS
        converter = object : javafx.util.StringConverter<Long>() {
            override fun toString(v: Long?): String = if (v == null) "" else "${v} ms"
            override fun fromString(s: String?): Long = s?.filter { it.isDigit() }?.toLongOrNull()
                ?: AsyncPerfProfiler.DEFAULT_SAMPLE_INTERVAL_MS
        }
    }

    private data class StageRowWidgets(
        val stageId: String,
        val keyI18n: String,
        val nameLabel: Label,
        val bar: ProgressBar,
        val pctLabel: Label,
    )

    private val stageRows: List<StageRowWidgets> = listOf(
        Triple("CPU_JIT", "speed.profiler.stage.cpu", "speed-bar-cpu"),
        Triple("ISP_CMOS", "speed.profiler.stage.isp", "speed-bar-isp"),
        Triple("VPU", "speed.profiler.stage.vpu", "speed-bar-vpu"),
        Triple("SCALER", "speed.profiler.stage.scaler", "speed-bar-scaler"),
        Triple("RENDER", "speed.profiler.stage.render", "speed-bar-render"),
        Triple("IO_AUDIO", "speed.profiler.stage.io_audio", "speed-bar-scaler"),
        Triple("MMIO_SCHED", "speed.profiler.stage.mmio", "speed-bar-mmio"),
        Triple("PACER_IDLE", "speed.profiler.stage.idle", "speed-bar-idle"),
    ).map { (stageId, i18nKey, barStyle) ->
        val nameLbl = Label().apply {
            styleClass += "studio-setting-label"
            textProperty().bind(I18n.bind(i18nKey))
        }
        val bar = ProgressBar(0.0).apply {
            styleClass += listOf("studio-vu-bar", barStyle)
            maxWidth = Double.MAX_VALUE
            prefHeight = 9.0
            minHeight = 9.0
            HBox.setHgrow(this, Priority.ALWAYS)
        }
        val pctLbl = Label(" 0.0%").apply {
            styleClass += "studio-telemetry-val"
            minWidth = 46.0
            alignment = Pos.CENTER_RIGHT
        }
        StageRowWidgets(stageId, i18nKey, nameLbl, bar, pctLbl)
    }

    private val hotspotsArea = TextArea().apply {
        id = "speed-profiler-hotspots"
        isEditable = false
        isWrapText = false
        prefRowCount = 5
        minHeight = 96.0
        prefHeight = 112.0
    }

    private val localeListener = ChangeListener<Locale> { _, _, _ ->
        refreshDynamicText()
    }

    val root: VBox = buildRoot()

    init {
        I18n.localeProperty.addListener(localeListener)
        refreshDynamicText()
        redrawTrendChart(emptyList())
    }

    fun dispose() {
        I18n.localeProperty.removeListener(localeListener)
    }

    private fun buildRoot(): VBox {
        // Card 1: Live Speed & Max Ceiling Dashboard
        val dashboardHeader = HBox(
            8.0,
            Label().apply {
                styleClass += "studio-section-title"
                textProperty().bind(I18n.bind("speed.dashboard.section"))
            },
            Region().apply { HBox.setHgrow(this, Priority.ALWAYS) },
            statusBadge,
        ).apply { alignment = Pos.CENTER_LEFT }

        actualTitleLabel.textProperty().bind(I18n.bind("speed.kpi.actual.title"))
        maxTitleLabel.textProperty().bind(I18n.bind("speed.kpi.max.title"))

        val actualTile = VBox(3.0, actualTitleLabel, actualValueLabel, actualSubLabel).apply {
            styleClass += "speed-kpi-tile"
            maxWidth = Double.MAX_VALUE
        }
        val maxTile = VBox(3.0, maxTitleLabel, maxValueLabel, maxSubLabel).apply {
            styleClass += listOf("speed-kpi-tile", "speed-kpi-tile-ceiling")
            maxWidth = Double.MAX_VALUE
        }
        val kpiGrid = GridPane().apply {
            hgap = 8.0
            vgap = 6.0
            columnConstraints.addAll(
                ColumnConstraints().apply { percentWidth = 50.0; hgrow = Priority.ALWAYS; isFillWidth = true },
                ColumnConstraints().apply { percentWidth = 50.0; hgrow = Priority.ALWAYS; isFillWidth = true },
            )
            add(actualTile, 0, 0)
            add(maxTile, 1, 0)
        }

        val dashboardCard = VBox(
            8.0,
            dashboardHeader,
            kpiGrid,
            telemetrySummaryLabel,
            trendCanvasHost,
            trendLegendLabel,
        ).apply { styleClass += "studio-card" }

        // Card 2: Speed Control
        val controlHeader = Label().apply {
            styleClass += "studio-section-title"
            textProperty().bind(I18n.bind("speed.control.section"))
        }
        val presetFlow = FlowPane(5.0, 5.0).apply {
            children.addAll(presetButtons)
            children.add(maxPresetButton)
        }
        val sliderHeader = HBox(
            8.0,
            sliderTitleLabel,
            Region().apply { HBox.setHgrow(this, Priority.ALWAYS) },
            sliderReadoutLabel,
        ).apply { alignment = Pos.CENTER_LEFT }
        val bottomControlRow = HBox(
            8.0,
            uncappedCheck,
            Region().apply { HBox.setHgrow(this, Priority.ALWAYS) },
            resetSpeedButton,
        ).apply { alignment = Pos.CENTER_LEFT }

        val controlCard = VBox(
            8.0,
            controlHeader,
            presetFlow,
            sliderHeader,
            speedSlider,
            bottomControlRow,
            controlUnavailableLabel,
        ).apply { styleClass += "studio-card" }

        // Card 3: Refactored Pipeline & Hotspot Profiler
        val profilerHeader = HBox(
            6.0,
            Label().apply {
                styleClass += "studio-section-title"
                textProperty().bind(I18n.bind("speed.profiler.section"))
            },
            Region().apply { HBox.setHgrow(this, Priority.ALWAYS) },
            ispBackendBadge,
            profilerStateBadge,
        ).apply { alignment = Pos.CENTER_LEFT }

        val intervalLabel = Label().apply {
            styleClass += "studio-setting-label"
            textProperty().bind(I18n.bind("speed.profiler.interval"))
        }
        val profilerControlsRow = HBox(
            6.0,
            profilerStartStopBtn,
            profilerResetBtn,
            Region().apply { HBox.setHgrow(this, Priority.ALWAYS) },
            intervalLabel,
            intervalCombo,
        ).apply { alignment = Pos.CENTER_LEFT }

        val reportActionsRow = HBox(
            6.0,
            sampleStacksCheck,
            Region().apply { HBox.setHgrow(this, Priority.ALWAYS) },
            openWebReportBtn,
            exportHtmlReportBtn,
        ).apply { alignment = Pos.CENTER_LEFT }

        val windowLabel = Label().apply {
            styleClass += "studio-setting-label"
            textProperty().bind(I18n.bind("speed.profiler.window_label"))
        }
        val windowSelectorRow = FlowPane(4.0, 4.0).apply {
            alignment = Pos.CENTER_LEFT
            children.add(windowLabel)
            children.add(windowAllBtn)
            children.addAll(windowPresetBtns)
            children.add(markNowWindowBtn)
        }

        val stageGrid = GridPane().apply {
            hgap = 8.0
            vgap = 5.0
            columnConstraints.addAll(
                ColumnConstraints().apply { minWidth = 78.0; prefWidth = 86.0; hgrow = Priority.NEVER },
                ColumnConstraints().apply { minWidth = 80.0; hgrow = Priority.ALWAYS; isFillWidth = true },
                ColumnConstraints().apply { minWidth = 46.0; hgrow = Priority.NEVER },
            )
            stageRows.forEachIndexed { idx, row ->
                add(row.nameLabel, 0, idx)
                add(row.bar, 1, idx)
                add(row.pctLabel, 2, idx)
            }
        }

        val hotspotsTitle = Label().apply {
            styleClass += "studio-table-head"
            textProperty().bind(I18n.bind("speed.profiler.hotspots.title"))
        }

        val profilerCard = VBox(
            8.0,
            profilerHeader,
            profilerControlsRow,
            reportActionsRow,
            windowSelectorRow,
            stageGrid,
            hotspotsTitle,
            hotspotsArea,
        ).apply { styleClass += "studio-card" }

        return VBox(10.0, dashboardCard, controlCard, profilerCard).apply {
            id = "emulation-speed-panel"
            padding = Insets(8.0, 8.0, 12.0, 8.0)
        }
    }

    fun observeSnapshot(snapshot: Map<String, Any?>) {
        val state = EmulationSpeedViewState.fromSnapshot(snapshot)
        latestState = state
        syncingUi = true
        try {
            val activePreset = EmulationSpeedViewState.matchPresetIndex(state.targetSpeed, state.uncapped)
            presetButtons.forEachIndexed { idx, btn ->
                btn.isSelected = (idx == activePreset)
                btn.isDisable = !state.pacerAvailable
            }
            maxPresetButton.isSelected = state.uncapped
            maxPresetButton.isDisable = !state.pacerAvailable

            if (!speedSlider.isValueChanging && !speedSlider.isPressed) {
                val clamped = state.targetSpeed.coerceIn(
                    EmulationSpeedViewState.SLIDER_MIN,
                    EmulationSpeedViewState.SLIDER_MAX,
                )
                speedSlider.value = clamped
            }
            if (!speedSlider.isPressed && !speedSlider.isValueChanging) {
                speedSlider.isDisable = !state.pacerAvailable
            }
            uncappedCheck.isSelected = state.uncapped
            uncappedCheck.isDisable = !state.pacerAvailable
            resetSpeedButton.isDisable = !state.pacerAvailable
            controlUnavailableLabel.isManaged = !state.pacerAvailable
            controlUnavailableLabel.isVisible = !state.pacerAvailable

            if (!intervalCombo.isShowing && state.sampleIntervalMs in EmulationSpeedViewState.INTERVAL_OPTIONS_MS) {
                intervalCombo.value = state.sampleIntervalMs
            }
            intervalCombo.isDisable = state.profilerActive
            // Keep Tier 2 JVM Call Tree toggle live-switchable while profiler is running (matches Web UI)
            if (state.profilerActive) {
                sampleStacksCheck.isSelected = state.sampleStacks
            }
            sampleStacksCheck.isDisable = false

            val shares = doubleArrayOf(
                state.cpuPct,
                state.ispPct,
                state.vpuPct,
                state.scalerPct,
                state.renderPct,
                state.ioAudioPct,
                state.mmioPct,
                state.pacerSleepPct,
            )
            for (i in stageRows.indices) {
                val row = stageRows[i]
                val pct = shares[i].coerceIn(0.0, 100.0)
                row.bar.progress = pct / 100.0
                row.pctLabel.text = EmulationSpeedViewState.formatSharePct(pct)
                val tipText = state.stageTooltips[row.stageId]
                if (tipText != null) {
                    val existing = row.bar.tooltip
                    if (existing == null) row.bar.tooltip = Tooltip(tipText) else existing.text = tipText
                }
            }
        } finally {
            syncingUi = false
        }
        refreshDynamicText()
        redrawTrendChart(state.history)
    }

    private fun refreshDynamicText() {
        val s = latestState
        if (s == null) {
            statusBadge.text = I18n.t("speed.badge.standby")
            updateBadgeTone("standby")
            actualValueLabel.text = "0.00x"
            actualSubLabel.text = "0%"
            maxValueLabel.text = "0.00x"
            maxSubLabel.text = "0%"
            telemetrySummaryLabel.text = I18n.t("speed.telemetry.summary", "0.0", "0.0M", "0")
            profilerStartStopBtn.text = I18n.t("speed.profiler.start")
            ispBackendBadge.text = I18n.t("speed.profiler.backend_badge", "NONE")
            profilerStateBadge.text = I18n.t("speed.profiler.state_idle", "0")
            hotspotsArea.text = I18n.t("speed.profiler.hotspots.empty")
            return
        }

        actualValueLabel.text = EmulationSpeedViewState.formatMultiplier(s.actualSpeed)
        val actualPctStr = EmulationSpeedViewState.formatPercent(s.actualSpeed)
        actualSubLabel.text = if (s.uncapped) {
            I18n.t("speed.kpi.actual.sub_uncapped", actualPctStr, I18n.t("speed.kpi.uncapped_tag"))
        } else {
            val tgtText = I18n.t("speed.kpi.target_fmt", EmulationSpeedViewState.formatMultiplier(s.targetSpeed))
            I18n.t("speed.kpi.actual.sub_paced", actualPctStr, tgtText)
        }

        maxValueLabel.text = EmulationSpeedViewState.formatMultiplier(s.maxAchievableSpeed)
        val maxPctStr = EmulationSpeedViewState.formatPercent(s.maxAchievableSpeed)
        maxSubLabel.text = if (!s.uncapped && s.headroomPercent >= 2.0) {
            val headroomStr = I18n.t("speed.kpi.headroom_fmt", String.format(Locale.ROOT, "%.0f%%", s.headroomPercent))
            I18n.t("speed.kpi.max.sub_headroom", maxPctStr, headroomStr)
        } else {
            I18n.t("speed.kpi.max.sub_cpu_bound", maxPctStr, I18n.t("speed.kpi.cpu_bound"))
        }

        val sliderText = if (s.uncapped) {
            I18n.t("speed.kpi.uncapped_tag")
        } else {
            "${EmulationSpeedViewState.formatMultiplier(s.targetSpeed)} (${EmulationSpeedViewState.formatPercent(s.targetSpeed)})"
        }
        if (!speedSlider.isValueChanging) {
            sliderReadoutLabel.text = sliderText
        }

        when {
            s.paused -> {
                statusBadge.text = I18n.t("speed.badge.paused")
                updateBadgeTone("standby")
            }
            !s.sessionRunning && s.actualSpeed <= 0.001 -> {
                statusBadge.text = I18n.t("speed.badge.standby")
                updateBadgeTone("standby")
            }
            s.realtimeStatus == AsyncPerfProfiler.RealtimeStatus.UNCAPPED.name -> {
                statusBadge.text = I18n.t("speed.badge.uncapped")
                updateBadgeTone("overclocked")
            }
            s.realtimeStatus == AsyncPerfProfiler.RealtimeStatus.THROTTLED_BELOW_TARGET.name -> {
                statusBadge.text = I18n.t("speed.badge.throttled")
                updateBadgeTone("throttled")
            }
            s.realtimeStatus == AsyncPerfProfiler.RealtimeStatus.OVERCLOCKED.name -> {
                statusBadge.text = I18n.t("speed.badge.overclocked")
                updateBadgeTone("overclocked")
            }
            else -> {
                statusBadge.text = I18n.t("speed.badge.locked")
                updateBadgeTone("locked")
            }
        }

        val mipsStr = String.format(Locale.ROOT, "%.1f", s.effectiveMips)
        val ticksM = String.format(Locale.ROOT, "%.1fM", s.virtualTicksPerSec / 1_000_000.0)
        telemetrySummaryLabel.text = I18n.t("speed.telemetry.summary", mipsStr, ticksM, s.resyncCount.toString())

        profilerStartStopBtn.text = I18n.t(if (s.profilerActive) "speed.profiler.stop" else "speed.profiler.start")
        ispBackendBadge.text = I18n.t("speed.profiler.backend_badge", s.ispBackend)
        val sampleCountStr = s.totalSamples.toString()
        profilerStateBadge.text = if (s.profilerActive) {
            I18n.t("speed.profiler.state_running", sampleCountStr)
        } else {
            I18n.t("speed.profiler.state_idle", sampleCountStr)
        }

        val nextHotspots = if (s.hotspotLines.isNotEmpty()) {
            s.hotspotLines.joinToString("\n")
        } else {
            I18n.t("speed.profiler.hotspots.empty")
        }
        if (hotspotsArea.text != nextHotspots) {
            hotspotsArea.text = nextHotspots
        }
    }

    private fun updateBadgeTone(tone: String) {
        statusBadge.styleClass.removeAll(
            "speed-status-locked",
            "speed-status-throttled",
            "speed-status-overclocked",
            "speed-status-standby",
        )
        statusBadge.styleClass += "speed-status-$tone"
    }

    private fun redrawTrendChart(points: List<EmulationSpeedViewState.TrendPoint>) {
        val w = trendCanvas.width
        val h = trendCanvas.height
        if (w <= 8.0 || h <= 8.0) return
        val gc = trendCanvas.graphicsContext2D
        gc.clearRect(0.0, 0.0, w, h)
        gc.fill = Color.web("#111010")
        gc.fillRect(0.0, 0.0, w, h)

        val padL = 6.0
        val padR = 6.0
        val padT = 8.0
        val padB = 8.0
        val plotW = (w - padL - padR).coerceAtLeast(10.0)
        val plotH = (h - padT - padB).coerceAtLeast(10.0)

        var peak = 1.5
        for (p in points) {
            peak = max(peak, max(p.actualSpeed, p.maxAchievableSpeed.coerceAtMost(8.0)))
        }
        val yMax = (peak * 1.15).coerceIn(1.5, 8.5)
        fun yOf(v: Double): Double {
            val norm = (v.coerceIn(0.0, yMax) / yMax)
            return padT + plotH * (1.0 - norm)
        }

        // Reference 1.0x horizontal dashed line
        val y1x = yOf(1.0)
        gc.stroke = Color.web("#474646")
        gc.lineWidth = 1.0
        gc.setLineDashes(4.0, 4.0)
        gc.strokeLine(padL, y1x, padL + plotW, y1x)
        gc.setLineDashes()

        if (points.size < 2) return

        val stepX = plotW / (points.size - 1).coerceAtLeast(1)

        // Max Achievable Speed line (dashed sky-blue ceiling)
        gc.stroke = Color.web("#7ab8eb")
        gc.lineWidth = 1.3
        gc.setLineDashes(3.0, 2.5)
        gc.beginPath()
        for (i in points.indices) {
            val x = padL + i * stepX
            val y = yOf(points[i].maxAchievableSpeed.coerceAtMost(yMax))
            if (i == 0) gc.moveTo(x, y) else gc.lineTo(x, y)
        }
        gc.stroke()
        gc.setLineDashes()

        // Actual Speed solid line
        val throttled = latestState?.realtimeStatus == AsyncPerfProfiler.RealtimeStatus.THROTTLED_BELOW_TARGET.name
        gc.stroke = if (throttled) Color.web("#f59e0b") else Color.web("#6fd38a")
        gc.lineWidth = 1.9
        gc.beginPath()
        for (i in points.indices) {
            val x = padL + i * stepX
            val y = yOf(points[i].actualSpeed)
            if (i == 0) gc.moveTo(x, y) else gc.lineTo(x, y)
        }
        gc.stroke()
    }
}
