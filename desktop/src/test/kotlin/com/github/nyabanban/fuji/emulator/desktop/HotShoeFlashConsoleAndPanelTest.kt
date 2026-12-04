package com.github.nyabanban.fuji.emulator.desktop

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
import com.github.nyabanban.fuji.emulator.desktop.console.ConsoleBackend
import com.github.nyabanban.fuji.emulator.desktop.console.EmulatorConsole
import com.github.nyabanban.fuji.emulator.desktop.i18n.I18n
import com.github.nyabanban.fuji.emulator.desktop.panels.HotShoeFlashPanel
import com.github.nyabanban.fuji.emulator.desktop.panels.HotShoeFlashViewState
import com.github.nyabanban.fuji.emulator.desktop.theme.UiThemeRegistry
import com.github.nyabanban.fuji.emulator.runtime.AsyncPerfProfiler
import com.github.nyabanban.fuji.emulator.runtime.FirmwareTelemetry
import javafx.application.Platform
import javafx.scene.Node
import javafx.scene.Parent
import javafx.scene.Scene
import javafx.scene.control.Button
import javafx.scene.control.ScrollPane
import javafx.scene.control.TextField
import javafx.scene.control.TitledPane
import javafx.scene.layout.VBox
import javafx.stage.Stage
import org.junit.jupiter.api.Assumptions.assumeFalse
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.awt.GraphicsEnvironment
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.nio.charset.StandardCharsets
import java.nio.file.Path
import java.time.LocalTime
import java.util.concurrent.CompletableFuture
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertTrue

class HotShoeFlashConsoleAndPanelTest {

    private class FakeFlashAndNorBackend(
        override val home: Path,
        override val telemetry: FirmwareTelemetry = FirmwareTelemetry(),
        override val profiler: AsyncPerfProfiler = AsyncPerfProfiler(telemetry),
    ) : ConsoleBackend {
        private val paused = AtomicBoolean(false)
        val patches = mutableListOf<Map<String, Any>>()
        val exportedPaths = mutableListOf<Path>()
        val writtenDats = mutableListOf<Path>()

        var profile = FlashProfile.DETACHED
        var mode = FlashMode.TTL
        var syncMode = FlashSyncMode.FRONT_CURTAIN
        var manualPowerRatio = 1.0
        var fecEv = 0.0
        var zoomMm = 50
        var autoFollowLensZoom = true
        var headPitchDeg = 0.0
        var chargeFraction = 1.0
        var faults = FlashFaultSpec()
        var seq = 0L
        var lastEmission: FlashEmissionEvent? = null

        override fun isPaused(): Boolean = paused.get()
        override fun setPaused(paused: Boolean): Boolean = this.paused.getAndSet(paused) != paused
        override fun isRunning(): Boolean = true
        override fun requestBoot(): String = "Already running"
        override fun requestStop(): String = "Stopping"
        override fun listComponents(): List<String> = listOf("flash-image", "hotshoe-flash")

        override fun norFlashStatus(): Map<String, Any?> = mapOf(
            "unifiedNorMode" to true,
            "norFlashFile" to home.resolve("flash/nor-flash.bin").toString(),
            "length" to 67_108_864L,
            "sha256" to "abcdef0123456789deadbeef",
            "writable" to true,
            "factoryFlashFile" to "nor-flash-2.13.bin",
            "eraseCommitted" to 2L,
            "programCommitted" to 5L,
        )

        override fun flashDatIntoNor(datPath: Path, preserveCalibration: Boolean): Map<String, Any?> {
            writtenDats.add(datPath)
            return mapOf("sha256" to "1122334455667788", "seg0Length" to 16_000_000L)
        }

        override fun exportNorFlash(outputPath: Path): Map<String, Any?> {
            exportedPaths.add(outputPath)
            return mapOf("sha256" to "9988776655443322")
        }

        override fun componentState(componentId: String): Map<String, Any?>? = when (componentId) {
            "flash-image" -> mapOf("mode" to "raw-nor-image-v1", "eraseCount" to 2L, "programCount" to 5L)
            "hotshoe-flash" -> mapOf(
                "profile" to profile.name,
                "mode" to mode.name,
                "syncMode" to syncMode.name,
                "manualPowerRatio" to manualPowerRatio,
                "fecEv" to fecEv,
                "zoomMm" to zoomMm,
                "autoFollowLensZoom" to autoFollowLensZoom,
                "headPitchDeg" to headPitchDeg,
                "chargeFraction" to chargeFraction,
            )
            else -> null
        }

        override fun patchComponent(componentId: String, changes: Map<String, Any>): Map<String, Any?> {
            require(componentId == "hotshoe-flash")
            patches += LinkedHashMap(changes)
            changes["profile"]?.let { profile = FlashProfile.valueOf(it.toString()) }
            changes["mode"]?.let { mode = FlashMode.valueOf(it.toString()) }
            changes["syncMode"]?.let { syncMode = FlashSyncMode.valueOf(it.toString()) }
            changes["manualPowerRatio"]?.let { manualPowerRatio = (it as Number).toDouble() }
            changes["fecEv"]?.let { fecEv = (it as Number).toDouble() }
            changes["zoomMm"]?.let { zoomMm = (it as Number).toInt() }
            changes["autoFollowLensZoom"]?.let { autoFollowLensZoom = it as Boolean }
            changes["headPitchDeg"]?.let { headPitchDeg = (it as Number).toDouble() }
            changes["faultSeed"]?.let { faults = faults.copy(seed = (it as Number).toLong()) }
            changes["mainMisfireRate"]?.let { faults = faults.copy(mainMisfireRate = (it as Number).toDouble()) }
            changes["syncOffsetUs"]?.let { faults = faults.copy(syncOffsetUs = (it as Number).toDouble()) }
            return componentState("hotshoe-flash")!!
        }

        override fun hotShoeFlashTelemetry(): FlashTelemetry = FlashTelemetry(
            profile = profile,
            attached = profile != FlashProfile.DETACHED,
            uartReady = profile != FlashProfile.DETACHED,
            protocolMode = if (profile == FlashProfile.EF_X500_TTL_HSS) FlashProtocolMode.MODERN_MODE2 else FlashProtocolMode.NONE,
            mode = mode,
            syncMode = syncMode,
            manualPowerRatio = manualPowerRatio,
            fecEv = fecEv,
            zoomMm = zoomMm,
            autoFollowLensZoom = autoFollowLensZoom,
            effectiveZoomMm = zoomMm,
            guideNumberIso100At105mm = 50.0,
            effectiveGuideNumber = 50.0,
            colorTempKelvin = 5600.0,
            headPitchDeg = headPitchDeg,
            chargeState = if (chargeFraction >= 0.99) FlashChargeState.FULL else FlashChargeState.EMPTY,
            chargeFraction = chargeFraction,
            capacitorVoltageV = 330.0 * chargeFraction,
            maxVoltageV = 330.0,
            tubeTemperatureC = 28.5,
            thermalLockout = false,
            multiCount = 5,
            multiFrequencyHz = 10,
            gpio12Pin4High = profile != FlashProfile.DETACHED,
            gpio11Pin10Ready = profile != FlashProfile.DETACHED,
            hssActive = syncMode == FlashSyncMode.HSS_FP,
            preFlashesFired = 0L,
            mainFlashesFired = seq,
            misfires = 0L,
            spiTransactions = 12L,
            spiCrcErrors = 0L,
            spiDrops = 0L,
            uartFramesReceived = 2L,
            uartChecksumErrors = 0L,
            uartDrops = 0L,
            contactBounces = 0L,
            syncOffsetAppliedUs = faults.syncOffsetUs,
            lastEmission = lastEmission,
            faults = faults,
        )

        override fun triggerHotShoeTestFlash(isPreFlash: Boolean): FlashEmissionEvent {
            val evt = FlashEmissionEvent(
                sequence = ++seq,
                kind = if (isPreFlash) FlashBurstKind.PRE_FLASH else FlashBurstKind.MAIN_FLASH,
                syncMode = syncMode,
                startTick = 1000L,
                nominalTriggerTick = 1000L,
                durationUs = 2400.0,
                quenchDurationUs = 2400.0,
                isHssTrain = false,
                hssFrequencyHz = 0.0,
                energyJoules = if (isPreFlash) 2.5 else 80.0,
                powerRatio = if (isPreFlash) 1.0 / 32.0 else manualPowerRatio,
                effectiveGuideNumberMeters = 50.0,
                beamHalfAngleDeg = 23.0,
                zoomMm = zoomMm,
                headPitchDeg = headPitchDeg,
                bounceAttenuation = 1.0,
                colorTempKelvin = 5600.0,
                spectralWeightsRgb = Triple(1.0, 1.0, 1.0),
                capacitorVoltageBeforeV = 330.0,
                capacitorVoltageAfterV = 66.0,
                misfired = false,
            )
            lastEmission = evt
            chargeFraction = 0.2
            return evt
        }

        override fun forceRechargeHotShoeFlash(): FlashTelemetry {
            chargeFraction = 1.0
            return hotShoeFlashTelemetry()
        }

        override fun captureDisplay(portName: String): ConsoleBackend.CapturedFrame? = null
    }

    @Test
    fun cliFlashAndHotShoeSubcommandsCoexistWithNorFlashAndValidateArgs(@TempDir dir: Path) {
        val backend = FakeFlashAndNorBackend(dir)
        val out = ByteArrayOutputStream()
        val console = EmulatorConsole(
            backend = backend,
            input = ByteArrayInputStream(ByteArray(0)),
            output = out,
            interactivePrompt = false,
            timeSupplier = { LocalTime.of(14, 15, 0) },
        )

        assertNotNull(console.registry.resolve("flash"))
        assertNotNull(console.registry.resolve("hotshoe"))
        assertNotNull(console.registry.resolve("strobe"))
        assertNotNull(console.registry.resolve("speedlight"))
        assertNotNull(console.registry.resolve("hotshoe-flash"))

        // NOR flash status + hotshoe combined output; NOR write/export still route cleanly
        assertTrue(console.executeLine("flash status"))
        assertTrue(console.executeLine("flash write firmware/GXUP0004.DAT"))
        assertTrue(console.executeLine("flash export nor-backup.bin"))

        // Hot-shoe subcommands via flash & hotshoe aliases
        assertTrue(console.executeLine("flash mount ef-x500"))
        assertTrue(console.executeLine("hotshoe status"))
        assertTrue(console.executeLine("strobe mode manual"))
        assertTrue(console.executeLine("speedlight power 1/4"))
        assertTrue(console.executeLine("hotshoe-flash fec +1.5"))
        assertTrue(console.executeLine("flash sync hss"))
        assertTrue(console.executeLine("flash zoom 85"))
        assertTrue(console.executeLine("flash zoom auto"))
        assertTrue(console.executeLine("flash pitch 60"))
        assertTrue(console.executeLine("flash fault mainMisfireRate 25%"))
        assertTrue(console.executeLine("flash fault syncOffsetUs -1500"))
        assertTrue(console.executeLine("flash fault seed 999"))
        assertTrue(console.executeLine("flash test-fire"))
        assertTrue(console.executeLine("flash test-fire pre"))
        assertTrue(console.executeLine("flash recharge"))
        assertTrue(console.executeLine("flash fault reset"))
        assertTrue(console.executeLine("flash reset-faults"))
        assertTrue(console.executeLine("flash detach"))

        // Invalid usages
        assertTrue(console.executeLine("flash mount bogus"))
        assertTrue(console.executeLine("flash mode bogus"))
        assertTrue(console.executeLine("flash power 1/1024"))
        assertTrue(console.executeLine("flash fec 5.0"))
        assertTrue(console.executeLine("flash sync invalid"))
        assertTrue(console.executeLine("flash zoom 10"))
        assertTrue(console.executeLine("flash pitch 120"))
        assertTrue(console.executeLine("flash fault unknown 0.5"))
        assertTrue(console.executeLine("flash fault mainMisfireRate 2.0"))

        assertEquals(1, backend.writtenDats.size)
        assertEquals(1, backend.exportedPaths.size)
        assertTrue(backend.patches.any { it["profile"] == FlashProfile.EF_X500_TTL_HSS.name })
        assertTrue(backend.patches.any { it["mode"] == FlashMode.MANUAL.name })
        assertTrue(backend.patches.any { it["manualPowerRatio"] == 0.25 })
        assertTrue(backend.patches.any { it["fecEv"] == 1.5 })
        assertTrue(backend.patches.any { it["syncMode"] == FlashSyncMode.HSS_FP.name })
        assertTrue(backend.patches.any { it["zoomMm"] == 85L && it["autoFollowLensZoom"] == false })
        assertTrue(backend.patches.any { it["autoFollowLensZoom"] == true })
        assertTrue(backend.patches.any { it["headPitchDeg"] == 60.0 })
        assertTrue(backend.patches.any { it["mainMisfireRate"] == 0.25 })
        assertTrue(backend.patches.any { it["syncOffsetUs"] == -1500.0 })
        assertTrue(backend.patches.any { it["faultSeed"] == 999L })
        assertTrue(backend.patches.any { it["profile"] == FlashProfile.DETACHED.name })

        val text = out.toString(StandardCharsets.UTF_8)
        assertTrue(text.contains("NOR Flash [raw-nor-image-v1]:"), text)
        assertTrue(text.contains("Hot-Shoe Flash [DETACHED]:"), text)
        assertTrue(text.contains("Hot-Shoe Flash mounted: EF_X500_TTL_HSS"), text)
        assertTrue(text.contains("Hot-Shoe Flash test-fire #1: kind=MAIN_FLASH"), text)
        assertTrue(text.contains("Hot-Shoe Flash test-fire #2: kind=PRE_FLASH"), text)
        assertTrue(text.contains("Hot-Shoe Flash recharged: FULL"), text)
        assertTrue(text.contains("Unknown flash profile \"bogus\"."), text)
        assertTrue(text.contains("Unknown fault key \"unknown\"."), text)
    }

    @Test
    fun panelResolvesFlashPortAndViewStateFormatsAllSixLocalesHeadless() {
        val root = IntegrationTest().fixture()
        try {
            IntegrationTest().host(root) { owner, host ->
                val port = owner.submit { HotShoeFlashPanel.resolveFlashPort(host) }.join()
                assertNotNull(port, "HotShoeFlashPanel must resolve FlashControlPort from ComponentHost")
                owner.submit {
                    host.patchLatestDirect(
                        "hotshoe-flash",
                        mapOf("profile" to FlashProfile.EF_X500_TTL_HSS.name, "mode" to FlashMode.MANUAL.name),
                        persistToDisk = false,
                    )
                }.join()
                val evt = owner.submit { port.triggerTestFlash(isPreFlash = false) }.join()
                val tel = owner.submit { port.telemetry() }.join()
                val snap = host.snapshot().join()
                val vsTel = HotShoeFlashViewState.fromTelemetry(tel)
                val vsSnap = assertNotNull(HotShoeFlashViewState.fromSnapshot(snap))
                assertEquals(evt.sequence, vsTel.lastEmissionSequence)
                assertEquals(vsTel.profile, vsSnap.profile)
                assertEquals(vsTel.protocolMode, vsSnap.protocolMode)
                try {
                    for (locale in I18n.supportedLanguageCodes()) {
                        I18n.setLocale(locale)
                        assertTrue(vsTel.protocolBadgeText().isNotBlank())
                        assertTrue(vsTel.capLabelText().isNotBlank())
                        assertTrue(vsTel.thermalLabelText().isNotBlank())
                        assertTrue(vsTel.busLabelText().isNotBlank())
                        assertTrue(vsTel.fireLabelText().isNotBlank())
                        assertTrue(vsTel.lastEmissionText().isNotBlank())
                    }
                } finally {
                    I18n.resetToDefault()
                }
            }
        } finally {
            root.toFile().deleteRecursively()
        }
    }

    @Test
    fun panelResolvesFlashControlPortFiresAndFits380pxAcrossLocalesAndThemes() {
        assumeFalse(GraphicsEnvironment.isHeadless(), "Requires a graphical JavaFX session")
        val root = IntegrationTest().fixture()
        try {
            IntegrationTest().host(root) { owner, host ->
                val port = owner.submit { HotShoeFlashPanel.resolveFlashPort(host) }.join()
                assertNotNull(port, "HotShoeFlashPanel must resolve FlashControlPort from ComponentHost")

                val task = FutureTask {
                    I18n.resetToDefault()
                    Platform.setImplicitExit(false)
                    val stage = Stage()
                    val statuses = mutableListOf<String>()
                    val errors = mutableListOf<Throwable>()
                    try {
                        val panel = HotShoeFlashPanel.createForHost(
                            host = host,
                            owner = owner,
                            patchComponent = { id, changes ->
                                owner.submit { host.patchLatestDirect(id, changes, persistToDisk = false) }
                            },
                            onStatus = { statuses += it },
                            onError = { errors += it },
                        )
                        val sidebar = VBox(8.0, panel.root).apply { styleClass += "studio-sidebar" }
                        val scroll = ScrollPane(sidebar).apply {
                            isFitToWidth = true
                            hbarPolicy = ScrollPane.ScrollBarPolicy.NEVER
                            styleClass += "studio-sidebar"
                        }
                        val scene = Scene(scroll, 380.0, 760.0)
                        stage.scene = scene
                        stage.width = 380.0
                        stage.height = 760.0
                        UiThemeRegistry.applyToScene(scene, UiThemeRegistry.origin())
                        stage.show()

                        val initialSnap = host.snapshot().join()
                        panel.observeSnapshot(initialSnap)

                        val mountBtn = assertNotNull(panel.root.lookup("#hotshoe-mount-toggle") as? Button)
                        val testFireBtn = assertNotNull(panel.root.lookup("#hotshoe-test-fire-btn") as? Button)
                        val rechargeBtn = assertNotNull(panel.root.lookup("#hotshoe-recharge-btn") as? Button)
                        val faultsPane = assertNotNull(panel.root.lookup("#hotshoe-faults-pane") as? TitledPane)
                        val seedField = assertNotNull(panel.root.lookup("#hotshoe-fault-seed-field") as? TextField)
                        val seedBtn = assertNotNull(panel.root.lookup("#hotshoe-fault-seed-btn") as? Button)
                        val resetFaultsBtn = assertNotNull(panel.root.lookup("#hotshoe-fault-reset-btn") as? Button)

                        assertTrue(testFireBtn.isDisabled, "Test fire must start disabled while DETACHED")

                        // Mount EF-X500 via panel button and wait for owner patch + telemetry refresh
                        mountBtn.fire()
                        waitCondition(5_000L) {
                            owner.submit { port.telemetry().profile == FlashProfile.EF_X500_TTL_HSS }.join() &&
                                !testFireBtn.isDisabled
                        }

                        // Apply custom RNG seed in fault injection pane
                        faultsPane.isExpanded = true
                        seedField.text = "777888"
                        seedBtn.fire()
                        waitCondition(5_000L) {
                            owner.submit { port.telemetry().faults.seed == 777888L }.join()
                        }

                        // Trigger test fire & recharge via panel buttons
                        testFireBtn.fire()
                        waitCondition(5_000L) {
                            owner.submit { port.telemetry().mainFlashesFired >= 1L }.join()
                        }
                        rechargeBtn.fire()
                        waitCondition(5_000L) {
                            owner.submit { port.telemetry().chargeState == FlashChargeState.FULL }.join()
                        }

                        // Reset faults
                        resetFaultsBtn.fire()
                        waitCondition(5_000L) {
                            owner.submit { port.telemetry().faults.seed == FlashFaultSpec.DEFAULT_SEED }.join()
                        }

                        // Refresh snapshot back to panel and check <= 380px width across ALL 6 locales & ALL 5 themes!
                        panel.observeSnapshot(host.snapshot().join())
                        for (locale in I18n.supportedLanguageCodes()) {
                            I18n.setLocale(locale)
                            for (theme in UiThemeRegistry.builtInThemes()) {
                                UiThemeRegistry.applyToScene(scene, theme)
                                for (expanded in listOf(false, true)) {
                                    faultsPane.isExpanded = expanded
                                    scene.root.applyCss()
                                    scene.root.layout()
                                    val sceneW = scene.width.takeIf { it > 0.0 } ?: 380.0
                                    val rootW = panel.root.boundsInLocal.width
                                    assertTrue(
                                        rootW <= 380.0 + 1.0,
                                        "HotShoeFlashPanel root width overflowed 380px ($rootW) for locale=$locale theme=${theme.id} faultsExpanded=$expanded",
                                    )
                                    val offenders = findOverflowingNodes(panel.root, sceneW)
                                    assertEquals(
                                        emptyList(),
                                        offenders,
                                        "Overflowing nodes inside HotShoeFlashPanel for locale=$locale theme=${theme.id} faultsExpanded=$expanded: $offenders",
                                    )
                                }
                            }
                        }
                        assertEquals(emptyList(), errors, "Unexpected UI errors: $errors")
                        assertTrue(statuses.isNotEmpty(), "Expected live status callbacks from panel actions")
                        I18n.resetToDefault()
                    } finally {
                        stage.close()
                    }
                    "ok"
                }
                try {
                    Platform.startup(task)
                } catch (_: IllegalStateException) {
                    Platform.runLater(task)
                }
                assertEquals("ok", task.get(30, TimeUnit.SECONDS))
            }
        } finally {
            root.toFile().deleteRecursively()
        }
    }

    private fun waitCondition(timeoutMs: Long, predicate: () -> Boolean) {
        val deadline = System.currentTimeMillis() + timeoutMs
        while (System.currentTimeMillis() < deadline) {
            if (predicate()) return
            Thread.sleep(15L)
        }
        assertTrue(predicate(), "Timed out after ${timeoutMs}ms waiting for panel/host state synchronization")
    }

    private fun findOverflowingNodes(root: Node, maxSceneX: Double): List<String> {
        val out = mutableListOf<String>()
        fun walk(node: Node) {
            if (node.isVisible && node.isManaged) {
                val b = node.localToScene(node.boundsInLocal)
                if (b.maxX > maxSceneX + 1.5) {
                    out += "${node.javaClass.simpleName}#${node.id ?: ""}(maxX=${b.maxX} > $maxSceneX)"
                }
            }
            if (node is Parent) {
                for (child in node.childrenUnmodifiable) walk(child)
            }
        }
        walk(root)
        return out
    }
}
