package com.github.nyabanban.fuji.emulator.desktop.panels

import com.github.nyabanban.fuji.emulator.api.FlashBurstKind
import com.github.nyabanban.fuji.emulator.api.FlashChargeState
import com.github.nyabanban.fuji.emulator.api.FlashControlPort
import com.github.nyabanban.fuji.emulator.api.FlashEmissionEvent
import com.github.nyabanban.fuji.emulator.api.FlashFaultSpec
import com.github.nyabanban.fuji.emulator.api.FlashMode
import com.github.nyabanban.fuji.emulator.api.FlashProfile
import com.github.nyabanban.fuji.emulator.api.FlashProtocolMode
import com.github.nyabanban.fuji.emulator.api.FlashSyncMode
import com.github.nyabanban.fuji.emulator.api.FlashTelemetry
import com.github.nyabanban.fuji.emulator.desktop.i18n.I18n
import com.github.nyabanban.fuji.emulator.runtime.ComponentHost
import com.github.nyabanban.fuji.emulator.runtime.OwnerLoop
import javafx.application.Platform
import javafx.geometry.Insets
import javafx.geometry.Pos
import javafx.scene.control.Button
import javafx.scene.control.CheckBox
import javafx.scene.control.ComboBox
import javafx.scene.control.Label
import javafx.scene.control.ListCell
import javafx.scene.control.ProgressBar
import javafx.scene.control.Slider
import javafx.scene.control.TextField
import javafx.scene.control.TitledPane
import javafx.scene.layout.FlowPane
import javafx.scene.layout.HBox
import javafx.scene.layout.Priority
import javafx.scene.layout.Region
import javafx.scene.layout.VBox
import javafx.util.StringConverter
import java.util.Locale
import java.util.concurrent.CompletableFuture
import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * Immutable UI view-state parsed from either a live [FlashTelemetry] ([FlashControlPort])
 * or a `hotshoe-flash` component snapshot entry.
 */
data class HotShoeFlashViewState(
    val loaded: Boolean = false,
    val profile: FlashProfile = FlashProfile.DETACHED,
    val attached: Boolean = false,
    val protocolMode: FlashProtocolMode = FlashProtocolMode.NONE,
    val mode: FlashMode = FlashMode.TTL,
    val syncMode: FlashSyncMode = FlashSyncMode.FRONT_CURTAIN,
    val manualPowerRatio: Double = 1.0,
    val fecEv: Double = 0.0,
    val zoomMm: Int = 50,
    val autoFollowLensZoom: Boolean = true,
    val effectiveZoomMm: Int = 50,
    val effectiveGuideNumber: Double = 0.0,
    val headPitchDeg: Double = 0.0,
    val chargeState: FlashChargeState = FlashChargeState.FULL,
    val chargeFraction: Double = 1.0,
    val capacitorVoltageV: Double = 0.0,
    val maxVoltageV: Double = 330.0,
    val tubeTemperatureC: Double = 25.0,
    val thermalLockout: Boolean = false,
    val preFlashesFired: Long = 0L,
    val mainFlashesFired: Long = 0L,
    val misfires: Long = 0L,
    val spiTransactions: Long = 0L,
    val spiCrcErrors: Long = 0L,
    val spiDrops: Long = 0L,
    val uartFramesReceived: Long = 0L,
    val uartChecksumErrors: Long = 0L,
    val uartDrops: Long = 0L,
    val lastEmissionSequence: Long? = null,
    val lastEmissionKind: FlashBurstKind? = null,
    val lastEmissionEnergyJ: Double = 0.0,
    val lastEmissionDurationUs: Double = 0.0,
    val lastEmissionVoltBeforeV: Double = 0.0,
    val lastEmissionVoltAfterV: Double = 0.0,
    val lastEmissionMisfired: Boolean = false,
    val faults: FlashFaultSpec = FlashFaultSpec(),
) {
    fun protocolBadgeText(): String = when {
        profile == FlashProfile.DETACHED || !attached -> I18n.t("hotshoe.telemetry.proto_detached")
        protocolMode == FlashProtocolMode.MODERN_MODE2 -> I18n.t("hotshoe.telemetry.proto_mode2")
        protocolMode == FlashProtocolMode.LEGACY_MODE1 -> I18n.t("hotshoe.telemetry.proto_mode1")
        else -> I18n.t("hotshoe.telemetry.proto_xsync")
    }

    fun capLabelText(): String {
        val pct = (chargeFraction * 100.0).roundToInt().coerceIn(0, 100)
        return I18n.t("hotshoe.telemetry.cap", chargeState.name, pct, capacitorVoltageV)
    }

    fun thermalLabelText(): String = I18n.t(
        if (thermalLockout) "hotshoe.telemetry.temp_lockout" else "hotshoe.telemetry.temp_normal",
        tubeTemperatureC,
    )

    fun busLabelText(): String = I18n.t(
        "hotshoe.telemetry.bus",
        spiTransactions,
        spiDrops,
        spiCrcErrors,
        uartFramesReceived,
        uartDrops,
        uartChecksumErrors,
    )

    fun fireLabelText(): String = I18n.t(
        "hotshoe.telemetry.fires",
        preFlashesFired,
        mainFlashesFired,
        misfires,
        effectiveGuideNumber,
    )

    fun lastEmissionText(): String {
        val seq = lastEmissionSequence ?: return I18n.t("hotshoe.telemetry.last_none")
        val kind = lastEmissionKind?.name ?: "MAIN_FLASH"
        return if (lastEmissionMisfired) {
            I18n.t("hotshoe.telemetry.last_misfire", seq, kind)
        } else {
            I18n.t(
                "hotshoe.telemetry.last_fmt",
                seq,
                kind,
                lastEmissionEnergyJ,
                lastEmissionDurationUs,
                lastEmissionVoltBeforeV,
                lastEmissionVoltAfterV,
            )
        }
    }

    companion object {
        val DEFAULT = HotShoeFlashViewState()

        fun fromTelemetry(t: FlashTelemetry): HotShoeFlashViewState = HotShoeFlashViewState(
            loaded = true,
            profile = t.profile,
            attached = t.attached,
            protocolMode = t.protocolMode,
            mode = t.mode,
            syncMode = t.syncMode,
            manualPowerRatio = t.manualPowerRatio,
            fecEv = t.fecEv,
            zoomMm = t.zoomMm,
            autoFollowLensZoom = t.autoFollowLensZoom,
            effectiveZoomMm = t.effectiveZoomMm,
            effectiveGuideNumber = t.effectiveGuideNumber,
            headPitchDeg = t.headPitchDeg,
            chargeState = t.chargeState,
            chargeFraction = t.chargeFraction,
            capacitorVoltageV = t.capacitorVoltageV,
            maxVoltageV = t.maxVoltageV,
            tubeTemperatureC = t.tubeTemperatureC,
            thermalLockout = t.thermalLockout,
            preFlashesFired = t.preFlashesFired,
            mainFlashesFired = t.mainFlashesFired,
            misfires = t.misfires,
            spiTransactions = t.spiTransactions,
            spiCrcErrors = t.spiCrcErrors,
            spiDrops = t.spiDrops,
            uartFramesReceived = t.uartFramesReceived,
            uartChecksumErrors = t.uartChecksumErrors,
            uartDrops = t.uartDrops,
            lastEmissionSequence = t.lastEmission?.sequence,
            lastEmissionKind = t.lastEmission?.kind,
            lastEmissionEnergyJ = t.lastEmission?.energyJoules ?: 0.0,
            lastEmissionDurationUs = t.lastEmission?.durationUs ?: 0.0,
            lastEmissionVoltBeforeV = t.lastEmission?.capacitorVoltageBeforeV ?: 0.0,
            lastEmissionVoltAfterV = t.lastEmission?.capacitorVoltageAfterV ?: 0.0,
            lastEmissionMisfired = t.lastEmission?.misfired ?: false,
            faults = t.faults,
        )

        @Suppress("UNCHECKED_CAST")
        fun fromSnapshot(snapshot: Map<String, Any?>): HotShoeFlashViewState? {
            val comps = snapshot["components"] as? List<Map<String, Any?>> ?: return null
            val comp = comps.firstOrNull { it["id"] == "hotshoe-flash" } ?: return null
            val cfg = comp["config"] as? Map<String, Any?>
            val st = comp["state"] as? Map<String, Any?>
            return fromMaps(cfg, st)
        }

        @Suppress("UNCHECKED_CAST")
        fun fromMaps(config: Map<String, Any?>?, state: Map<String, Any?>?): HotShoeFlashViewState {
            if (config == null && state == null) return DEFAULT
            fun str(k: String, def: String): String =
                (state?.get(k) as? String) ?: (config?.get(k) as? String) ?: def
            fun dbl(k: String, def: Double): Double =
                ((state?.get(k) as? Number) ?: (config?.get(k) as? Number))?.toDouble() ?: def
            fun lng(k: String, def: Long): Long =
                ((state?.get(k) as? Number) ?: (config?.get(k) as? Number))?.toLong() ?: def
            fun bool(k: String, def: Boolean): Boolean =
                (state?.get(k) as? Boolean) ?: (config?.get(k) as? Boolean) ?: def

            val profile = runCatching { FlashProfile.valueOf(str("profile", FlashProfile.DETACHED.name)) }
                .getOrDefault(FlashProfile.DETACHED)
            val proto = runCatching { FlashProtocolMode.valueOf(str("protocolMode", FlashProtocolMode.NONE.name)) }
                .getOrDefault(FlashProtocolMode.NONE)
            val mode = runCatching { FlashMode.valueOf(str("mode", FlashMode.TTL.name)) }
                .getOrDefault(FlashMode.TTL)
            val sync = runCatching { FlashSyncMode.valueOf(str("syncMode", FlashSyncMode.FRONT_CURTAIN.name)) }
                .getOrDefault(FlashSyncMode.FRONT_CURTAIN)
            val chargeState = runCatching { FlashChargeState.valueOf(str("chargeState", FlashChargeState.FULL.name)) }
                .getOrDefault(FlashChargeState.FULL)
            val lastMap = state?.get("lastEmission") as? Map<String, Any?>
            val lastKind = (lastMap?.get("kind") as? String)?.let {
                runCatching { FlashBurstKind.valueOf(it) }.getOrNull()
            }

            return HotShoeFlashViewState(
                loaded = true,
                profile = profile,
                attached = bool("attached", profile != FlashProfile.DETACHED),
                protocolMode = proto,
                mode = mode,
                syncMode = sync,
                manualPowerRatio = dbl("manualPowerRatio", 1.0).coerceIn(1.0 / 512.0, 1.0),
                fecEv = dbl("fecEv", 0.0).coerceIn(-3.0, 3.0),
                zoomMm = lng("zoomMm", 50L).toInt().coerceIn(20, 200),
                autoFollowLensZoom = bool("autoFollowLensZoom", true),
                effectiveZoomMm = lng("effectiveZoomMm", lng("zoomMm", 50L)).toInt().coerceIn(20, 200),
                effectiveGuideNumber = dbl("effectiveGuideNumber", 0.0),
                headPitchDeg = dbl("headPitchDeg", 0.0).coerceIn(0.0, 90.0),
                chargeState = chargeState,
                chargeFraction = dbl("chargeFraction", if (profile == FlashProfile.DETACHED) 0.0 else 1.0).coerceIn(0.0, 1.0),
                capacitorVoltageV = dbl("capacitorVoltageV", 0.0),
                maxVoltageV = dbl("maxVoltageV", 330.0),
                tubeTemperatureC = dbl("tubeTemperatureC", 25.0),
                thermalLockout = bool("thermalLockout", false),
                preFlashesFired = lng("preFlashesFired", 0L),
                mainFlashesFired = lng("mainFlashesFired", 0L),
                misfires = lng("misfires", 0L),
                spiTransactions = lng("spiTransactions", 0L),
                spiCrcErrors = lng("spiCrcErrors", 0L),
                spiDrops = lng("spiDrops", 0L),
                uartFramesReceived = lng("uartFramesReceived", 0L),
                uartChecksumErrors = lng("uartChecksumErrors", 0L),
                uartDrops = lng("uartDrops", 0L),
                lastEmissionSequence = (lastMap?.get("sequence") as? Number)?.toLong(),
                lastEmissionKind = lastKind,
                lastEmissionEnergyJ = (lastMap?.get("energyJoules") as? Number)?.toDouble() ?: 0.0,
                lastEmissionDurationUs = (lastMap?.get("durationUs") as? Number)?.toDouble() ?: 0.0,
                lastEmissionVoltBeforeV = (lastMap?.get("capacitorVoltageBeforeV") as? Number)?.toDouble() ?: 0.0,
                lastEmissionVoltAfterV = (lastMap?.get("capacitorVoltageAfterV") as? Number)?.toDouble() ?: 0.0,
                lastEmissionMisfired = (lastMap?.get("misfired") as? Boolean) ?: false,
                faults = FlashFaultSpec(
                    seed = lng("faultSeed", FlashFaultSpec.DEFAULT_SEED),
                    mainMisfireRate = dbl("mainMisfireRate", 0.0).coerceIn(0.0, 1.0),
                    preFlashMisfireRate = dbl("preFlashMisfireRate", 0.0).coerceIn(0.0, 1.0),
                    spiPacketDropRate = dbl("spiPacketDropRate", 0.0).coerceIn(0.0, 1.0),
                    spiCrcErrorRate = dbl("spiCrcErrorRate", 0.0).coerceIn(0.0, 1.0),
                    uartPacketDropRate = dbl("uartPacketDropRate", 0.0).coerceIn(0.0, 1.0),
                    uartChecksumErrorRate = dbl("uartChecksumErrorRate", 0.0).coerceIn(0.0, 1.0),
                    readyStallRate = dbl("readyStallRate", 0.0).coerceIn(0.0, 1.0),
                    extraRecycleDelayMs = dbl("extraRecycleDelayMs", 0.0).coerceIn(0.0, 30_000.0),
                    syncJitterUs = dbl("syncJitterUs", 0.0).coerceIn(0.0, 50_000.0),
                    syncOffsetUs = dbl("syncOffsetUs", 0.0).coerceIn(-50_000.0, 50_000.0),
                    contactBounceRate = dbl("contactBounceRate", 0.0).coerceIn(0.0, 1.0),
                ),
            )
        }
    }
}

/**
 * Studio sidebar accessory panel controlling the decoupled `:components:hotshoe-flash` subsystem
 * via [FlashControlPort] and `hotshoe-flash` settings/telemetry.
 */
class HotShoeFlashPanel(
    private val patchComponent: (String, Map<String, Any>) -> CompletableFuture<*>,
    private val fetchTelemetryAsync: (() -> CompletableFuture<FlashTelemetry?>)? = null,
    private val triggerFlashAsync: ((Boolean) -> CompletableFuture<FlashEmissionEvent?>)? = null,
    private val forceRechargeAsync: (() -> CompletableFuture<FlashTelemetry?>)? = null,
    private val onStatus: (String) -> Unit = {},
    private val onError: (Throwable) -> Unit = {},
) {
    private data class PowerChoice(val label: String, val ratio: Double)

    val root: VBox = VBox(6.0).apply {
        id = "hotshoe-flash-panel"
        styleClass += "studio-card"
        minWidth = 0.0
        maxWidth = Double.MAX_VALUE
        padding = Insets(8.0)
    }

    private var syncing = false
    private var lastMountedProfile: FlashProfile = FlashProfile.EF_X500_TTL_HSS
    private var lastState: HotShoeFlashViewState = HotShoeFlashViewState.DEFAULT

    private val protocolBadge = Label().apply {
        id = "hotshoe-protocol-badge"
        styleClass += "studio-brand-badge"
        minWidth = 0.0
    }

    private val profileCombo = ComboBox<FlashProfile>().apply {
        id = "hotshoe-profile-combo"
        minWidth = 0.0
        prefWidth = 140.0
        maxWidth = Double.MAX_VALUE
        items.setAll(FlashProfile.entries)
        converter = object : StringConverter<FlashProfile>() {
            override fun toString(p: FlashProfile?): String = profileDisplayName(p ?: FlashProfile.DETACHED)
            override fun fromString(s: String?): FlashProfile = FlashProfile.DETACHED
        }
        setCellFactory {
            object : ListCell<FlashProfile>() {
                override fun updateItem(item: FlashProfile?, empty: Boolean) {
                    super.updateItem(item, empty)
                    text = if (empty || item == null) null else profileDisplayName(item)
                }
            }
        }
    }

    private val mountToggleBtn = Button().apply {
        id = "hotshoe-mount-toggle"
        styleClass += "studio-chip-btn"
        minWidth = Region.USE_PREF_SIZE
    }

    private val modeCombo = ComboBox<FlashMode>().apply {
        id = "hotshoe-mode-combo"
        minWidth = 0.0
        prefWidth = 96.0
        maxWidth = Double.MAX_VALUE
        items.setAll(FlashMode.entries)
    }

    private val syncCombo = ComboBox<FlashSyncMode>().apply {
        id = "hotshoe-sync-combo"
        minWidth = 0.0
        prefWidth = 110.0
        maxWidth = Double.MAX_VALUE
        items.setAll(FlashSyncMode.entries)
        converter = object : StringConverter<FlashSyncMode>() {
            override fun toString(m: FlashSyncMode?): String = syncDisplayName(m ?: FlashSyncMode.FRONT_CURTAIN)
            override fun fromString(s: String?): FlashSyncMode = FlashSyncMode.FRONT_CURTAIN
        }
        setCellFactory {
            object : ListCell<FlashSyncMode>() {
                override fun updateItem(item: FlashSyncMode?, empty: Boolean) {
                    super.updateItem(item, empty)
                    text = if (empty || item == null) null else syncDisplayName(item)
                }
            }
        }
    }

    private val powerCombo = ComboBox<PowerChoice>().apply {
        id = "hotshoe-power-combo"
        minWidth = 0.0
        prefWidth = 96.0
        maxWidth = Double.MAX_VALUE
        items.setAll(POWER_CHOICES)
        converter = object : StringConverter<PowerChoice>() {
            override fun toString(c: PowerChoice?): String = c?.label ?: "1/1"
            override fun fromString(s: String?): PowerChoice = POWER_CHOICES.first()
        }
    }

    private val fecValueLabel = Label("+0.0 EV").apply {
        styleClass += "studio-telemetry-val"
        minWidth = Region.USE_PREF_SIZE
    }
    private val fecSlider = Slider(-3.0, 3.0, 0.0).apply {
        id = "hotshoe-fec-slider"
        minWidth = 0.0
        maxWidth = Double.MAX_VALUE
        blockIncrement = 0.3
    }

    private val zoomAutoCheck = CheckBox().apply {
        id = "hotshoe-zoom-auto-check"
        textProperty().bind(I18n.bind("hotshoe.zoom.auto"))
        minWidth = 0.0
    }
    private val zoomValueLabel = Label("50 mm").apply {
        styleClass += "studio-telemetry-val"
        minWidth = Region.USE_PREF_SIZE
    }
    private val zoomSlider = Slider(24.0, 200.0, 50.0).apply {
        id = "hotshoe-zoom-slider"
        minWidth = 0.0
        maxWidth = Double.MAX_VALUE
        blockIncrement = 5.0
    }

    private val pitchValueLabel = Label("0°").apply {
        styleClass += "studio-telemetry-val"
        minWidth = Region.USE_PREF_SIZE
    }
    private val pitchSlider = Slider(0.0, 90.0, 0.0).apply {
        id = "hotshoe-pitch-slider"
        minWidth = 0.0
        maxWidth = Double.MAX_VALUE
        blockIncrement = 15.0
    }

    private val testFireBtn = Button().apply {
        id = "hotshoe-test-fire-btn"
        styleClass += "studio-chip-btn"
        textProperty().bind(I18n.bind("hotshoe.action.test_fire"))
        minWidth = 0.0
    }

    private val rechargeBtn = Button().apply {
        id = "hotshoe-recharge-btn"
        styleClass += "studio-chip-btn"
        textProperty().bind(I18n.bind("hotshoe.action.recharge"))
        minWidth = 0.0
    }

    // Live Hardware Telemetry
    private val chargeBar = ProgressBar(1.0).apply {
        id = "hotshoe-charge-bar"
        minWidth = 0.0
        maxWidth = Double.MAX_VALUE
        prefHeight = 10.0
    }
    private val chargeLabel = Label().apply {
        id = "hotshoe-charge-label"
        styleClass += "studio-telemetry-val"
        isWrapText = true
        minWidth = 0.0
    }
    private val thermalLabel = Label().apply {
        id = "hotshoe-thermal-label"
        styleClass += "studio-telemetry-val"
        isWrapText = true
        minWidth = 0.0
    }
    private val busCountersLabel = Label().apply {
        id = "hotshoe-bus-counters"
        styleClass += "studio-telemetry-val"
        isWrapText = true
        minWidth = 0.0
    }
    private val fireCountersLabel = Label().apply {
        id = "hotshoe-fire-counters"
        styleClass += "studio-telemetry-val"
        isWrapText = true
        minWidth = 0.0
    }
    private val lastEmissionLabel = Label().apply {
        id = "hotshoe-last-emission"
        styleClass += "studio-control-status"
        isWrapText = true
        minWidth = 0.0
    }

    // Fault Injection Controls
    private val seedField = TextField(FlashFaultSpec.DEFAULT_SEED.toString()).apply {
        id = "hotshoe-fault-seed-field"
        minWidth = 0.0
        prefWidth = 110.0
        maxWidth = Double.MAX_VALUE
    }
    private val seedApplyBtn = Button().apply {
        id = "hotshoe-fault-seed-btn"
        styleClass += "studio-chip-btn"
        textProperty().bind(I18n.bind("hotshoe.faults.seed_apply"))
        minWidth = Region.USE_PREF_SIZE
    }
    private val resetFaultsBtn = Button().apply {
        id = "hotshoe-fault-reset-btn"
        styleClass += "studio-chip-btn"
        textProperty().bind(I18n.bind("hotshoe.faults.reset"))
        maxWidth = Double.MAX_VALUE
    }

    private val mainMisfireSlider = percentFaultSlider("hotshoe-fault-main-misfire")
    private val mainMisfireVal = faultValueLabel("0%")
    private val preMisfireSlider = percentFaultSlider("hotshoe-fault-preflash-misfire")
    private val preMisfireVal = faultValueLabel("0%")
    private val spiDropSlider = percentFaultSlider("hotshoe-fault-spi-drop")
    private val spiDropVal = faultValueLabel("0%")
    private val spiCrcSlider = percentFaultSlider("hotshoe-fault-spi-crc")
    private val spiCrcVal = faultValueLabel("0%")
    private val uartDropSlider = percentFaultSlider("hotshoe-fault-uart-drop")
    private val uartDropVal = faultValueLabel("0%")
    private val uartCsumSlider = percentFaultSlider("hotshoe-fault-uart-csum")
    private val uartCsumVal = faultValueLabel("0%")
    private val readyStallSlider = percentFaultSlider("hotshoe-fault-ready-stall")
    private val readyStallVal = faultValueLabel("0%")
    private val contactBounceSlider = percentFaultSlider("hotshoe-fault-contact-bounce")
    private val contactBounceVal = faultValueLabel("0%")
    private val syncOffsetSlider = Slider(-10_000.0, 10_000.0, 0.0).apply {
        id = "hotshoe-fault-sync-offset"
        minWidth = 0.0
        maxWidth = Double.MAX_VALUE
        blockIncrement = 250.0
    }
    private val syncOffsetVal = faultValueLabel("0 us")
    private val syncJitterSlider = Slider(0.0, 5_000.0, 0.0).apply {
        id = "hotshoe-fault-sync-jitter"
        minWidth = 0.0
        maxWidth = Double.MAX_VALUE
        blockIncrement = 100.0
    }
    private val syncJitterVal = faultValueLabel("0 us")

    init {
        buildLayout()
        wireActions()
        applyViewState(HotShoeFlashViewState.DEFAULT)
        I18n.onLocaleChange {
            val refresh = {
                refreshDynamicTexts()
            }
            if (Platform.isFxApplicationThread()) refresh() else Platform.runLater(refresh)
        }
    }

    private fun percentFaultSlider(nodeId: String): Slider = Slider(0.0, 100.0, 0.0).apply {
        id = nodeId
        minWidth = 0.0
        maxWidth = Double.MAX_VALUE
        blockIncrement = 5.0
    }

    private fun faultValueLabel(initial: String): Label = Label(initial).apply {
        styleClass += "studio-telemetry-val"
        minWidth = Region.USE_PREF_SIZE
    }

    private fun profileDisplayName(p: FlashProfile): String = when (p) {
        FlashProfile.DETACHED -> I18n.t("hotshoe.profile.detached")
        FlashProfile.EF_X500_TTL_HSS -> I18n.t("hotshoe.profile.ef_x500")
        FlashProfile.EF_60_TTL_HSS -> I18n.t("hotshoe.profile.ef_60")
        FlashProfile.EF_42_LEGACY -> I18n.t("hotshoe.profile.ef_42")
        FlashProfile.MANUAL_XSYNC_ONLY -> I18n.t("hotshoe.profile.manual")
    }

    private fun syncDisplayName(s: FlashSyncMode): String = when (s) {
        FlashSyncMode.FRONT_CURTAIN -> I18n.t("hotshoe.sync.front")
        FlashSyncMode.REAR_CURTAIN -> I18n.t("hotshoe.sync.rear")
        FlashSyncMode.HSS_FP -> I18n.t("hotshoe.sync.hss")
    }

    private fun sliderRow(titleKey: String, valueLabel: Label, slider: Slider): VBox = VBox(
        2.0,
        HBox(
            6.0,
            Label().apply {
                textProperty().bind(I18n.bind(titleKey))
                styleClass += "studio-setting-label"
                minWidth = 0.0
            },
            Region().apply { HBox.setHgrow(this, Priority.ALWAYS) },
            valueLabel,
        ).apply { alignment = Pos.CENTER_LEFT; minWidth = 0.0 },
        slider,
    ).apply { minWidth = 0.0 }

    private fun buildLayout() {
        val header = HBox(
            6.0,
            Label().apply {
                textProperty().bind(I18n.bind("hotshoe.section"))
                styleClass += "studio-section-title"
                minWidth = 0.0
            },
            Region().apply { HBox.setHgrow(this, Priority.ALWAYS) },
            protocolBadge,
        ).apply { alignment = Pos.CENTER_LEFT; minWidth = 0.0 }

        val profileRow = HBox(
            6.0,
            profileCombo.apply { HBox.setHgrow(this, Priority.ALWAYS) },
            mountToggleBtn,
        ).apply { alignment = Pos.CENTER_LEFT; minWidth = 0.0 }

        val modeSyncRow = HBox(
            6.0,
            modeCombo.apply { HBox.setHgrow(this, Priority.ALWAYS) },
            syncCombo.apply { HBox.setHgrow(this, Priority.ALWAYS) },
        ).apply { alignment = Pos.CENTER_LEFT; minWidth = 0.0 }

        val powerRow = HBox(
            6.0,
            Label().apply {
                textProperty().bind(I18n.bind("hotshoe.power.label"))
                styleClass += "studio-setting-label"
                minWidth = 0.0
            },
            Region().apply { HBox.setHgrow(this, Priority.ALWAYS) },
            powerCombo,
        ).apply { alignment = Pos.CENTER_LEFT; minWidth = 0.0 }

        val zoomHeader = HBox(
            6.0,
            Label().apply {
                textProperty().bind(I18n.bind("hotshoe.zoom.label"))
                styleClass += "studio-setting-label"
                minWidth = 0.0
            },
            zoomAutoCheck,
            Region().apply { HBox.setHgrow(this, Priority.ALWAYS) },
            zoomValueLabel,
        ).apply { alignment = Pos.CENTER_LEFT; minWidth = 0.0 }

        val actionsRow = FlowPane(
            6.0,
            4.0,
            testFireBtn,
            rechargeBtn,
        ).apply { minWidth = 0.0 }

        val telemetryBox = VBox(
            3.0,
            chargeBar,
            chargeLabel,
            thermalLabel,
            busCountersLabel,
            fireCountersLabel,
            lastEmissionLabel,
        ).apply {
            minWidth = 0.0
            padding = Insets(2.0, 0.0, 2.0, 0.0)
        }

        val faultContent = VBox(
            5.0,
            HBox(
                6.0,
                Label().apply {
                    textProperty().bind(I18n.bind("hotshoe.faults.seed"))
                    styleClass += "studio-setting-label"
                    minWidth = 0.0
                },
                seedField.apply { HBox.setHgrow(this, Priority.ALWAYS) },
                seedApplyBtn,
            ).apply { alignment = Pos.CENTER_LEFT; minWidth = 0.0 },
            sliderRow("hotshoe.faults.main_misfire", mainMisfireVal, mainMisfireSlider),
            sliderRow("hotshoe.faults.pre_misfire", preMisfireVal, preMisfireSlider),
            sliderRow("hotshoe.faults.spi_drop", spiDropVal, spiDropSlider),
            sliderRow("hotshoe.faults.spi_crc", spiCrcVal, spiCrcSlider),
            sliderRow("hotshoe.faults.uart_drop", uartDropVal, uartDropSlider),
            sliderRow("hotshoe.faults.uart_csum", uartCsumVal, uartCsumSlider),
            sliderRow("hotshoe.faults.ready_stall", readyStallVal, readyStallSlider),
            sliderRow("hotshoe.faults.sync_offset", syncOffsetVal, syncOffsetSlider),
            sliderRow("hotshoe.faults.sync_jitter", syncJitterVal, syncJitterSlider),
            sliderRow("hotshoe.faults.contact_bounce", contactBounceVal, contactBounceSlider),
            resetFaultsBtn,
        ).apply { minWidth = 0.0 }

        val faultsPane = TitledPane().apply {
            id = "hotshoe-faults-pane"
            textProperty().bind(I18n.bind("hotshoe.faults.title"))
            content = faultContent
            isExpanded = false
            isAnimated = false
            minWidth = 0.0
            maxWidth = Double.MAX_VALUE
        }

        root.children.addAll(
            header,
            profileRow,
            modeSyncRow,
            powerRow,
            sliderRow("hotshoe.fec.label", fecValueLabel, fecSlider),
            zoomHeader,
            zoomSlider,
            sliderRow("hotshoe.pitch.label", pitchValueLabel, pitchSlider),
            actionsRow,
            telemetryBox,
            faultsPane,
        )
    }

    private fun sendPatch(changes: Map<String, Any>, statusMsg: String) {
        patchComponent("hotshoe-flash", changes).whenComplete { _, err ->
            if (err != null) {
                Platform.runLater { onError(err) }
            } else {
                Platform.runLater { onStatus(statusMsg) }
                refreshFromPortAsync()
            }
        }
    }

    private fun wireSliderCommit(slider: Slider, valueLabel: Label, formatter: (Double) -> String, onCommit: (Double) -> Unit) {
        slider.valueProperty().addListener { _, _, newVal ->
            valueLabel.text = formatter(newVal.toDouble())
        }
        slider.valueChangingProperty().addListener { _, wasChanging, changing ->
            if (!syncing && wasChanging && !changing) {
                onCommit(slider.value)
            }
        }
        slider.setOnMouseReleased {
            if (!syncing) {
                onCommit(slider.value)
            }
        }
    }

    private fun wireActions() {
        profileCombo.setOnAction {
            if (syncing) return@setOnAction
            val selected = profileCombo.value ?: return@setOnAction
            if (selected != FlashProfile.DETACHED) lastMountedProfile = selected
            sendPatch(mapOf("profile" to selected.name), I18n.t("hotshoe.status.profile", profileDisplayName(selected)))
        }
        mountToggleBtn.setOnAction {
            if (syncing) return@setOnAction
            val next = if (lastState.profile == FlashProfile.DETACHED) lastMountedProfile else FlashProfile.DETACHED
            if (next != FlashProfile.DETACHED) lastMountedProfile = next
            sendPatch(mapOf("profile" to next.name), I18n.t("hotshoe.status.profile", profileDisplayName(next)))
        }
        modeCombo.setOnAction {
            if (syncing) return@setOnAction
            val m = modeCombo.value ?: return@setOnAction
            sendPatch(mapOf("mode" to m.name), I18n.t("hotshoe.status.mode", m.name))
        }
        syncCombo.setOnAction {
            if (syncing) return@setOnAction
            val s = syncCombo.value ?: return@setOnAction
            sendPatch(mapOf("syncMode" to s.name), I18n.t("hotshoe.status.sync", syncDisplayName(s)))
        }
        powerCombo.setOnAction {
            if (syncing) return@setOnAction
            val choice = powerCombo.value ?: return@setOnAction
            sendPatch(mapOf("manualPowerRatio" to choice.ratio), I18n.t("hotshoe.status.power", choice.label))
        }
        wireSliderCommit(
            fecSlider,
            fecValueLabel,
            { v -> String.format(Locale.ROOT, "%+.1f EV", (v * 10.0).roundToInt() / 10.0) },
        ) { raw ->
            val ev = ((raw * 10.0).roundToInt() / 10.0).coerceIn(-3.0, 3.0)
            sendPatch(mapOf("fecEv" to ev), I18n.t("hotshoe.status.fec", String.format(Locale.ROOT, "%+.1f EV", ev)))
        }
        zoomAutoCheck.setOnAction {
            if (syncing) return@setOnAction
            val auto = zoomAutoCheck.isSelected
            zoomSlider.isDisable = auto
            sendPatch(
                mapOf("autoFollowLensZoom" to auto),
                I18n.t("hotshoe.status.zoom", if (auto) I18n.t("hotshoe.zoom.auto") else "${zoomSlider.value.roundToInt()} mm"),
            )
        }
        wireSliderCommit(
            zoomSlider,
            zoomValueLabel,
            { v -> "${v.roundToInt()} mm" },
        ) { raw ->
            val mm = raw.roundToInt().coerceIn(20, 200)
            sendPatch(mapOf("autoFollowLensZoom" to false, "zoomMm" to mm.toLong()), I18n.t("hotshoe.status.zoom", "$mm mm"))
        }
        wireSliderCommit(
            pitchSlider,
            pitchValueLabel,
            { v -> "${v.roundToInt()}°" },
        ) { raw ->
            val deg = raw.roundToInt().toDouble().coerceIn(0.0, 90.0)
            sendPatch(mapOf("headPitchDeg" to deg), I18n.t("hotshoe.status.pitch", "${deg.roundToInt()}°"))
        }

        testFireBtn.setOnAction {
            val trigger = triggerFlashAsync ?: return@setOnAction
            trigger(false).whenComplete { evt, err ->
                if (err != null) {
                    Platform.runLater { onError(err) }
                } else {
                    Platform.runLater {
                        if (evt != null) {
                            onStatus(I18n.t("hotshoe.status.test_fire", evt.sequence, if (evt.misfired) "MISFIRE" else evt.kind.name))
                        }
                    }
                    refreshFromPortAsync()
                }
            }
        }
        rechargeBtn.setOnAction {
            val recharge = forceRechargeAsync ?: return@setOnAction
            recharge().whenComplete { tel, err ->
                if (err != null) {
                    Platform.runLater { onError(err) }
                } else {
                    Platform.runLater {
                        if (tel != null) applyViewState(HotShoeFlashViewState.fromTelemetry(tel))
                        onStatus(I18n.t("hotshoe.status.recharged"))
                    }
                }
            }
        }

        seedApplyBtn.setOnAction {
            val parsed = seedField.text.trim().toLongOrNull()
            if (parsed == null) {
                onError(IllegalArgumentException("Invalid RNG seed: ${seedField.text}"))
                return@setOnAction
            }
            sendPatch(mapOf("faultSeed" to parsed), I18n.t("hotshoe.status.faults_updated"))
        }

        fun wireRateFault(slider: Slider, label: Label, key: String) {
            wireSliderCommit(slider, label, { v -> "${v.roundToInt()}%" }) { pct ->
                val rate = (pct / 100.0).coerceIn(0.0, 1.0)
                sendPatch(mapOf(key to rate), I18n.t("hotshoe.status.faults_updated"))
            }
        }
        wireRateFault(mainMisfireSlider, mainMisfireVal, "mainMisfireRate")
        wireRateFault(preMisfireSlider, preMisfireVal, "preFlashMisfireRate")
        wireRateFault(spiDropSlider, spiDropVal, "spiPacketDropRate")
        wireRateFault(spiCrcSlider, spiCrcVal, "spiCrcErrorRate")
        wireRateFault(uartDropSlider, uartDropVal, "uartPacketDropRate")
        wireRateFault(uartCsumSlider, uartCsumVal, "uartChecksumErrorRate")
        wireRateFault(readyStallSlider, readyStallVal, "readyStallRate")
        wireRateFault(contactBounceSlider, contactBounceVal, "contactBounceRate")

        wireSliderCommit(syncOffsetSlider, syncOffsetVal, { v -> "${v.roundToInt()} us" }) { raw ->
            sendPatch(mapOf("syncOffsetUs" to raw.roundToInt().toDouble()), I18n.t("hotshoe.status.faults_updated"))
        }
        wireSliderCommit(syncJitterSlider, syncJitterVal, { v -> "${v.roundToInt()} us" }) { raw ->
            sendPatch(mapOf("syncJitterUs" to raw.roundToInt().toDouble()), I18n.t("hotshoe.status.faults_updated"))
        }

        resetFaultsBtn.setOnAction {
            sendPatch(
                mapOf(
                    "faultSeed" to FlashFaultSpec.DEFAULT_SEED,
                    "mainMisfireRate" to 0.0,
                    "preFlashMisfireRate" to 0.0,
                    "spiPacketDropRate" to 0.0,
                    "spiCrcErrorRate" to 0.0,
                    "uartPacketDropRate" to 0.0,
                    "uartChecksumErrorRate" to 0.0,
                    "readyStallRate" to 0.0,
                    "extraRecycleDelayMs" to 0.0,
                    "syncJitterUs" to 0.0,
                    "syncOffsetUs" to 0.0,
                    "contactBounceRate" to 0.0,
                ),
                I18n.t("hotshoe.status.faults_reset"),
            )
        }
    }

    fun refreshFromPortAsync() {
        val fetcher = fetchTelemetryAsync ?: return
        fetcher().whenComplete { tel, _ ->
            if (tel != null) {
                Platform.runLater { applyViewState(HotShoeFlashViewState.fromTelemetry(tel)) }
            }
        }
    }

    fun observeTelemetry(telemetry: FlashTelemetry?) {
        if (telemetry == null) return
        applyViewState(HotShoeFlashViewState.fromTelemetry(telemetry))
    }

    fun observeSnapshot(snapshot: Map<String, Any?>) {
        val parsed = HotShoeFlashViewState.fromSnapshot(snapshot) ?: return
        applyViewState(parsed)
    }

    private fun refreshDynamicTexts() {
        val st = lastState
        syncing = true
        try {
            val savedProfile = profileCombo.value
            profileCombo.items.setAll(FlashProfile.entries)
            profileCombo.value = savedProfile ?: st.profile
            val savedSync = syncCombo.value
            syncCombo.items.setAll(FlashSyncMode.entries)
            syncCombo.value = savedSync ?: st.syncMode
        } finally {
            syncing = false
        }
        mountToggleBtn.text = I18n.t(
            if (st.profile == FlashProfile.DETACHED) "hotshoe.mount.btn_mount" else "hotshoe.mount.btn_detach",
        )
        protocolBadge.text = st.protocolBadgeText()
        chargeLabel.text = if (st.loaded) st.capLabelText() else I18n.t("hotshoe.telemetry.waiting")
        thermalLabel.text = if (st.loaded) st.thermalLabelText() else ""
        busCountersLabel.text = if (st.loaded) st.busLabelText() else ""
        fireCountersLabel.text = if (st.loaded) st.fireLabelText() else ""
        lastEmissionLabel.text = if (st.loaded) st.lastEmissionText() else ""
    }

    private fun applyViewState(st: HotShoeFlashViewState) {
        lastState = st
        if (st.profile != FlashProfile.DETACHED) {
            lastMountedProfile = st.profile
        }
        syncing = true
        try {
            if (profileCombo.value != st.profile) profileCombo.value = st.profile
            if (modeCombo.value != st.mode) modeCombo.value = st.mode
            if (syncCombo.value != st.syncMode) syncCombo.value = st.syncMode
            val nearestPower = POWER_CHOICES.minByOrNull { abs(it.ratio - st.manualPowerRatio) } ?: POWER_CHOICES.first()
            if (powerCombo.value != nearestPower) powerCombo.value = nearestPower

            if (!fecSlider.isValueChanging) {
                fecSlider.value = st.fecEv
                fecValueLabel.text = String.format(Locale.ROOT, "%+.1f EV", st.fecEv)
            }
            zoomAutoCheck.isSelected = st.autoFollowLensZoom
            zoomSlider.isDisable = st.autoFollowLensZoom
            if (!zoomSlider.isValueChanging) {
                zoomSlider.value = st.effectiveZoomMm.toDouble().coerceIn(24.0, 200.0)
                zoomValueLabel.text = "${st.effectiveZoomMm} mm"
            }
            if (!pitchSlider.isValueChanging) {
                pitchSlider.value = st.headPitchDeg
                pitchValueLabel.text = "${st.headPitchDeg.roundToInt()}°"
            }

            chargeBar.progress = if (st.profile == FlashProfile.DETACHED) 0.0 else st.chargeFraction.coerceIn(0.0, 1.0)
            val controlsDisabled = !st.loaded || st.profile == FlashProfile.DETACHED
            testFireBtn.isDisable = controlsDisabled || triggerFlashAsync == null
            rechargeBtn.isDisable = controlsDisabled || forceRechargeAsync == null

            if (!seedField.isFocused) {
                seedField.text = st.faults.seed.toString()
            }
            fun syncRate(slider: Slider, lbl: Label, rate: Double) {
                if (!slider.isValueChanging) {
                    val pct = (rate * 100.0).coerceIn(0.0, 100.0)
                    slider.value = pct
                    lbl.text = "${pct.roundToInt()}%"
                }
            }
            syncRate(mainMisfireSlider, mainMisfireVal, st.faults.mainMisfireRate)
            syncRate(preMisfireSlider, preMisfireVal, st.faults.preFlashMisfireRate)
            syncRate(spiDropSlider, spiDropVal, st.faults.spiPacketDropRate)
            syncRate(spiCrcSlider, spiCrcVal, st.faults.spiCrcErrorRate)
            syncRate(uartDropSlider, uartDropVal, st.faults.uartPacketDropRate)
            syncRate(uartCsumSlider, uartCsumVal, st.faults.uartChecksumErrorRate)
            syncRate(readyStallSlider, readyStallVal, st.faults.readyStallRate)
            syncRate(contactBounceSlider, contactBounceVal, st.faults.contactBounceRate)
            if (!syncOffsetSlider.isValueChanging) {
                syncOffsetSlider.value = st.faults.syncOffsetUs.coerceIn(-10_000.0, 10_000.0)
                syncOffsetVal.text = "${st.faults.syncOffsetUs.roundToInt()} us"
            }
            if (!syncJitterSlider.isValueChanging) {
                syncJitterSlider.value = st.faults.syncJitterUs.coerceIn(0.0, 5_000.0)
                syncJitterVal.text = "${st.faults.syncJitterUs.roundToInt()} us"
            }

            refreshDynamicTexts()
        } finally {
            syncing = false
        }
    }

    companion object {
        private val POWER_CHOICES: List<PowerChoice> = listOf(
            PowerChoice("1/1", 1.0),
            PowerChoice("1/2", 0.5),
            PowerChoice("1/4", 0.25),
            PowerChoice("1/8", 0.125),
            PowerChoice("1/16", 1.0 / 16.0),
            PowerChoice("1/32", 1.0 / 32.0),
            PowerChoice("1/64", 1.0 / 64.0),
            PowerChoice("1/128", 1.0 / 128.0),
            PowerChoice("1/256", 1.0 / 256.0),
            PowerChoice("1/512", 1.0 / 512.0),
        )

        /** Resolves [FlashControlPort] cleanly from an active [ComponentHost]. */
        fun resolveFlashPort(host: ComponentHost): FlashControlPort? =
            host.ports.find(FlashControlPort.PORT_NAME, FlashControlPort::class.java)

        /**
         * Builds a [HotShoeFlashPanel] wired directly to [ComponentHost] via [OwnerLoop],
         * reading [FlashControlPort] and issuing live setting patches safely on the owner thread.
         */
        fun createForHost(
            host: ComponentHost,
            owner: OwnerLoop,
            patchComponent: (String, Map<String, Any>) -> CompletableFuture<*>,
            onStatus: (String) -> Unit = {},
            onError: (Throwable) -> Unit = {},
        ): HotShoeFlashPanel = HotShoeFlashPanel(
            patchComponent = patchComponent,
            fetchTelemetryAsync = {
                owner.submit<FlashTelemetry?> { resolveFlashPort(host)?.telemetry() }
            },
            triggerFlashAsync = { preFlash ->
                owner.submit<FlashEmissionEvent?> {
                    resolveFlashPort(host)?.triggerTestFlash(isPreFlash = preFlash)
                }
            },
            forceRechargeAsync = {
                owner.submit<FlashTelemetry?> {
                    val port = resolveFlashPort(host) ?: return@submit null
                    port.forceRechargeFull()
                    port.telemetry()
                }
            },
            onStatus = onStatus,
            onError = onError,
        )
    }
}
