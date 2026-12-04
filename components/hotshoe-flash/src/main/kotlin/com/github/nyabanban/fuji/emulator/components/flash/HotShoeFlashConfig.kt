package com.github.nyabanban.fuji.emulator.components.flash

import com.github.nyabanban.fuji.emulator.api.ComponentDescriptor
import com.github.nyabanban.fuji.emulator.api.FlashMode
import com.github.nyabanban.fuji.emulator.api.FlashProfile
import com.github.nyabanban.fuji.emulator.api.FlashProtocolMode
import com.github.nyabanban.fuji.emulator.api.FlashSyncMode
import com.github.nyabanban.fuji.emulator.api.Setting
import com.github.nyabanban.fuji.emulator.api.ValueKind

/**
 * Hardware electrical and optical specification sheet for each supported [FlashProfile].
 */
data class FlashUnitSpec(
    val profile: FlashProfile,
    val protocolMode: FlashProtocolMode,
    val guideNumberIso100At105mm: Double,
    val maxEnergyJoules: Double,
    val maxVoltageV: Double,
    val nominalRecycleTimeMs: Double,
    val supportsHss: Boolean,
    val supportsTtl: Boolean,
    val supportsMulti: Boolean,
    val minZoomMm: Int,
    val maxZoomMm: Int,
    val minPowerDenominator: Int,
    val spiDeviceByte0: Int,
    val mode2UnitId: Int,
    val modelName: String,
) {
    val minPowerRatio: Double get() = 1.0 / minPowerDenominator.toDouble()

    companion object {
        fun forProfile(profile: FlashProfile): FlashUnitSpec = when (profile) {
            FlashProfile.DETACHED -> FlashUnitSpec(
                profile = FlashProfile.DETACHED,
                protocolMode = FlashProtocolMode.NONE,
                guideNumberIso100At105mm = 0.0,
                maxEnergyJoules = 0.0,
                maxVoltageV = 0.0,
                nominalRecycleTimeMs = 0.0,
                supportsHss = false,
                supportsTtl = false,
                supportsMulti = false,
                minZoomMm = 24,
                maxZoomMm = 105,
                minPowerDenominator = 1,
                spiDeviceByte0 = 0x0F,
                mode2UnitId = 0x00,
                modelName = "DETACHED",
            )

            FlashProfile.EF_X500_TTL_HSS -> FlashUnitSpec(
                profile = FlashProfile.EF_X500_TTL_HSS,
                protocolMode = FlashProtocolMode.MODERN_MODE2,
                guideNumberIso100At105mm = 50.0,
                maxEnergyJoules = 80.0,
                maxVoltageV = 330.0,
                nominalRecycleTimeMs = 2_500.0,
                supportsHss = true,
                supportsTtl = true,
                supportsMulti = true,
                minZoomMm = 24,
                maxZoomMm = 105,
                minPowerDenominator = 512,
                spiDeviceByte0 = 0x52, // bit 7:5 == 0x40 (Mode 2) | bit 4 == 0x10 (HSS/capability) | type 2
                mode2UnitId = 0x50,
                modelName = "EF-X500",
            )

            FlashProfile.EF_60_TTL_HSS -> FlashUnitSpec(
                profile = FlashProfile.EF_60_TTL_HSS,
                protocolMode = FlashProtocolMode.MODERN_MODE2,
                // GN60 @ 200mm equals GN60 / sqrt(200/105) ≈ 43.5m @ 105mm base rating;
                // overrideable via guideNumberIso100At105mm setting when customized.
                guideNumberIso100At105mm = 43.5,
                maxEnergyJoules = 96.0,
                maxVoltageV = 330.0,
                nominalRecycleTimeMs = 3_000.0,
                supportsHss = true,
                supportsTtl = true,
                supportsMulti = true,
                minZoomMm = 24,
                maxZoomMm = 200,
                minPowerDenominator = 256,
                spiDeviceByte0 = 0x53, // bit 7:5 == 0x40 (Mode 2) | bit 4 == 0x10 | type 3
                mode2UnitId = 0x60,
                modelName = "EF-60",
            )

            FlashProfile.EF_42_LEGACY -> FlashUnitSpec(
                profile = FlashProfile.EF_42_LEGACY,
                protocolMode = FlashProtocolMode.LEGACY_MODE1,
                guideNumberIso100At105mm = 42.0,
                maxEnergyJoules = 64.0,
                maxVoltageV = 330.0,
                nominalRecycleTimeMs = 3_500.0,
                supportsHss = false,
                supportsTtl = true,
                supportsMulti = false,
                minZoomMm = 24,
                maxZoomMm = 105,
                minPowerDenominator = 64,
                spiDeviceByte0 = 0x12, // bit 7:5 == 0x00 (Mode 1) | bit 4 == 0x10 (TTL) | type 2
                mode2UnitId = 0x00,
                modelName = "EF-42",
            )

            FlashProfile.MANUAL_XSYNC_ONLY -> FlashUnitSpec(
                profile = FlashProfile.MANUAL_XSYNC_ONLY,
                protocolMode = FlashProtocolMode.NONE,
                guideNumberIso100At105mm = 36.0,
                maxEnergyJoules = 45.0,
                maxVoltageV = 330.0,
                nominalRecycleTimeMs = 3_000.0,
                supportsHss = false,
                supportsTtl = false,
                supportsMulti = false,
                minZoomMm = 35,
                maxZoomMm = 35,
                minPowerDenominator = 128,
                spiDeviceByte0 = 0x0F,
                mode2UnitId = 0x00,
                modelName = "XSYNC-MANUAL",
            )
        }
    }
}

/**
 * Validated runtime configuration for the Fujifilm GFX100S hot-shoe flash component.
 */
data class HotShoeFlashConfig(
    val profile: FlashProfile = FlashProfile.DETACHED,
    val mode: FlashMode = FlashMode.TTL,
    val syncMode: FlashSyncMode = FlashSyncMode.FRONT_CURTAIN,
    val manualPowerRatio: Double = 1.0,
    val fecEv: Double = 0.0,
    val zoomMm: Int = 50,
    val autoFollowLensZoom: Boolean = true,
    val guideNumberIso100At105mm: Double? = null,
    val colorTempKelvin: Double = DEFAULT_COLOR_TEMP_K,
    val headPitchDeg: Double = 0.0,
    val initialChargeFraction: Double = 1.0,
    val multiCount: Int = 5,
    val multiFrequencyHz: Int = 10,
    val recycleMultiplier: Double = 1.0,
) {
    init {
        require(manualPowerRatio.isFinite() && manualPowerRatio in (1.0 / 512.0)..1.0) {
            "manualPowerRatio must be in [1/512, 1.0], got $manualPowerRatio"
        }
        require(fecEv.isFinite() && fecEv in -3.0..3.0) {
            "fecEv must be in [-3.0, +3.0], got $fecEv"
        }
        require(zoomMm in 20..200) {
            "zoomMm must be in [20, 200], got $zoomMm"
        }
        require(guideNumberIso100At105mm == null || (guideNumberIso100At105mm.isFinite() && guideNumberIso100At105mm in 1.0..200.0)) {
            "guideNumberIso100At105mm must be in [1.0, 200.0], got $guideNumberIso100At105mm"
        }
        require(colorTempKelvin.isFinite() && colorTempKelvin in 2_000.0..12_000.0) {
            "colorTempKelvin must be in [2000, 12000], got $colorTempKelvin"
        }
        require(headPitchDeg.isFinite() && headPitchDeg in 0.0..90.0) {
            "headPitchDeg must be in [0, 90], got $headPitchDeg"
        }
        require(initialChargeFraction.isFinite() && initialChargeFraction in 0.0..1.0) {
            "initialChargeFraction must be in [0.0, 1.0], got $initialChargeFraction"
        }
        require(multiCount in 1..100) {
            "multiCount must be in [1, 100], got $multiCount"
        }
        require(multiFrequencyHz in 1..199) {
            "multiFrequencyHz must be in [1, 199], got $multiFrequencyHz"
        }
        require(recycleMultiplier.isFinite() && recycleMultiplier in 0.1..10.0) {
            "recycleMultiplier must be in [0.1, 10.0], got $recycleMultiplier"
        }
    }

    val unitSpec: FlashUnitSpec get() = FlashUnitSpec.forProfile(profile)

    val effectiveGuideNumberAt105mm: Double
        get() = guideNumberIso100At105mm ?: unitSpec.guideNumberIso100At105mm

    fun resolveZoomMm(lensFocalLengthMm: Double?): Int {
        val spec = unitSpec
        val raw = if (autoFollowLensZoom && lensFocalLengthMm != null && lensFocalLengthMm.isFinite()) {
            lensFocalLengthMm.toInt()
        } else {
            zoomMm
        }
        return raw.coerceIn(spec.minZoomMm, spec.maxZoomMm)
    }

    fun effectiveSyncMode(): FlashSyncMode =
        if (syncMode == FlashSyncMode.HSS_FP && !unitSpec.supportsHss) {
            FlashSyncMode.FRONT_CURTAIN
        } else {
            syncMode
        }

    fun effectiveFlashMode(): FlashMode {
        val spec = unitSpec
        return when {
            profile == FlashProfile.DETACHED -> FlashMode.OFF
            profile == FlashProfile.MANUAL_XSYNC_ONLY && mode != FlashMode.OFF -> FlashMode.MANUAL
            mode == FlashMode.MULTI && !spec.supportsMulti -> FlashMode.MANUAL
            mode == FlashMode.TTL && !spec.supportsTtl -> FlashMode.MANUAL
            else -> mode
        }
    }

    fun toScalarMap(faults: FlashFaultConfig = FlashFaultConfig()): Map<String, Any> = linkedMapOf(
        "profile" to profile.name,
        "mode" to mode.name,
        "syncMode" to syncMode.name,
        "manualPowerRatio" to manualPowerRatio,
        "fecEv" to fecEv,
        "zoomMm" to zoomMm.toLong(),
        "autoFollowLensZoom" to autoFollowLensZoom,
        "guideNumberIso100At105mm" to (guideNumberIso100At105mm ?: 0.0),
        "colorTempKelvin" to colorTempKelvin,
        "headPitchDeg" to headPitchDeg,
        "initialChargeFraction" to initialChargeFraction,
        "multiCount" to multiCount.toLong(),
        "multiFrequencyHz" to multiFrequencyHz.toLong(),
        "recycleMultiplier" to recycleMultiplier,
        "faultSeed" to faults.seed,
        "mainMisfireRate" to faults.mainMisfireRate,
        "preFlashMisfireRate" to faults.preFlashMisfireRate,
        "spiPacketDropRate" to faults.spiPacketDropRate,
        "spiCrcErrorRate" to faults.spiCrcErrorRate,
        "uartPacketDropRate" to faults.uartPacketDropRate,
        "uartChecksumErrorRate" to faults.uartChecksumErrorRate,
        "readyStallRate" to faults.readyStallRate,
        "extraRecycleDelayMs" to faults.extraRecycleDelayMs,
        "syncJitterUs" to faults.syncJitterUs,
        "syncOffsetUs" to faults.syncOffsetUs,
        "contactBounceRate" to faults.contactBounceRate,
    )

    companion object {
        const val DEFAULT_COLOR_TEMP_K = 5_600.0

        val SETTINGS: List<Setting> = listOf(
            Setting(
                "profile",
                ValueKind.TEXT,
                FlashProfile.DETACHED.name,
                choices = FlashProfile.entries.map { it.name },
                live = true,
                description = "Hot-shoe flash profile (DETACHED, EF_X500_TTL_HSS, EF_60_TTL_HSS, EF_42_LEGACY, MANUAL_XSYNC_ONLY).",
            ),
            Setting(
                "mode",
                ValueKind.TEXT,
                FlashMode.TTL.name,
                choices = FlashMode.entries.map { it.name },
                live = true,
                description = "Flash exposure control mode (TTL, MANUAL, MULTI, OFF).",
            ),
            Setting(
                "syncMode",
                ValueKind.TEXT,
                FlashSyncMode.FRONT_CURTAIN.name,
                choices = FlashSyncMode.entries.map { it.name },
                live = true,
                description = "Curtain synchronization mode (FRONT_CURTAIN, REAR_CURTAIN, HSS_FP).",
            ),
            Setting(
                "manualPowerRatio",
                ValueKind.DECIMAL,
                1.0,
                minimum = 1.0 / 512.0,
                maximum = 1.0,
                live = true,
                description = "Fractional flash power ratio from 1/512 to 1/1 (1.0).",
            ),
            Setting(
                "fecEv",
                ValueKind.DECIMAL,
                0.0,
                minimum = -3.0,
                maximum = 3.0,
                live = true,
                description = "Flash Exposure Compensation in EV (-3.0..+3.0).",
            ),
            Setting(
                "zoomMm",
                ValueKind.INTEGER,
                50L,
                minimum = 20.0,
                maximum = 200.0,
                live = true,
                description = "Flash reflector zoom head position in mm (20..200).",
            ),
            Setting(
                "autoFollowLensZoom",
                ValueKind.BOOLEAN,
                true,
                live = true,
                description = "Track attached lens focal length automatically when zooming.",
            ),
            Setting(
                "guideNumberIso100At105mm",
                ValueKind.DECIMAL,
                0.0,
                minimum = 0.0,
                maximum = 200.0,
                live = true,
                description = "Optional custom Guide Number (m @ ISO 100, 105mm); 0.0 uses profile default.",
            ),
            Setting(
                "colorTempKelvin",
                ValueKind.DECIMAL,
                DEFAULT_COLOR_TEMP_K,
                minimum = 2_000.0,
                maximum = 12_000.0,
                live = true,
                description = "Xenon discharge correlated color temperature in Kelvin (default 5600 K).",
            ),
            Setting(
                "headPitchDeg",
                ValueKind.DECIMAL,
                0.0,
                minimum = 0.0,
                maximum = 90.0,
                live = true,
                description = "Flash head tilt angle in degrees (0 = direct, 45..90 = ceiling bounce).",
            ),
            Setting(
                "initialChargeFraction",
                ValueKind.DECIMAL,
                1.0,
                minimum = 0.0,
                maximum = 1.0,
                live = false,
                description = "Initial normalized HV capacitor charge fraction (0.0..1.0).",
            ),
            Setting(
                "multiCount",
                ValueKind.INTEGER,
                5L,
                minimum = 1.0,
                maximum = 100.0,
                live = true,
                description = "Stroboscopic MULTI flash burst count (1..100).",
            ),
            Setting(
                "multiFrequencyHz",
                ValueKind.INTEGER,
                10L,
                minimum = 1.0,
                maximum = 199.0,
                live = true,
                description = "Stroboscopic MULTI flash repetition frequency in Hz (1..199).",
            ),
            Setting(
                "recycleMultiplier",
                ValueKind.DECIMAL,
                1.0,
                minimum = 0.1,
                maximum = 10.0,
                live = true,
                description = "Multiplier on capacitor RC recharge time constant (battery health).",
            ),
        ) + FlashFaultConfig.SETTINGS

        val DESCRIPTOR: ComponentDescriptor = ComponentDescriptor(
            id = "hotshoe-flash",
            version = "0.0.1",
            settings = SETTINGS,
        )

        fun normalizeConfig(raw: Map<String, Any>): Map<String, Any> {
            val defaults = SETTINGS.associate { it.key to it.default }
            return (defaults + raw).mapValues { (key, value) ->
                SETTINGS.firstOrNull { it.key == key }?.validate(value) ?: value
            }
        }

        fun fromMap(map: Map<String, Any?>): HotShoeFlashConfig {
            val customGn = (map["guideNumberIso100At105mm"] as? Number)?.toDouble() ?: 0.0
            return HotShoeFlashConfig(
                profile = FlashProfile.valueOf((map["profile"] as? String) ?: FlashProfile.DETACHED.name),
                mode = FlashMode.valueOf((map["mode"] as? String) ?: FlashMode.TTL.name),
                syncMode = FlashSyncMode.valueOf((map["syncMode"] as? String) ?: FlashSyncMode.FRONT_CURTAIN.name),
                manualPowerRatio = (map["manualPowerRatio"] as? Number)?.toDouble() ?: 1.0,
                fecEv = (map["fecEv"] as? Number)?.toDouble() ?: 0.0,
                zoomMm = ((map["zoomMm"] as? Number)?.toInt()) ?: 50,
                autoFollowLensZoom = (map["autoFollowLensZoom"] as? Boolean) ?: true,
                guideNumberIso100At105mm = customGn.takeIf { it > 0.0 },
                colorTempKelvin = (map["colorTempKelvin"] as? Number)?.toDouble() ?: DEFAULT_COLOR_TEMP_K,
                headPitchDeg = (map["headPitchDeg"] as? Number)?.toDouble() ?: 0.0,
                initialChargeFraction = (map["initialChargeFraction"] as? Number)?.toDouble() ?: 1.0,
                multiCount = ((map["multiCount"] as? Number)?.toInt()) ?: 5,
                multiFrequencyHz = ((map["multiFrequencyHz"] as? Number)?.toInt()) ?: 10,
                recycleMultiplier = (map["recycleMultiplier"] as? Number)?.toDouble() ?: 1.0,
            )
        }
    }
}
