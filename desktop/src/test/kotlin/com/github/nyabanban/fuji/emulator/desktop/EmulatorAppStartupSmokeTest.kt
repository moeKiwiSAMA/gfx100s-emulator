package com.github.nyabanban.fuji.emulator.desktop

import com.github.nyabanban.fuji.emulator.desktop.i18n.I18n
import com.github.nyabanban.fuji.emulator.desktop.theme.UserProfile
import com.github.nyabanban.fuji.emulator.desktop.theme.UserProfileStore
import com.github.nyabanban.fuji.emulator.runtime.RelaxedPeripheralFallback
import javafx.application.Platform
import javafx.scene.control.Button
import javafx.scene.control.CheckBox
import javafx.scene.control.ScrollPane
import javafx.scene.control.TabPane
import javafx.stage.Stage
import javafx.stage.Window
import javafx.stage.WindowEvent
import org.junit.jupiter.api.Assumptions.assumeFalse
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.awt.GraphicsEnvironment
import java.nio.file.Path
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertSame
import kotlin.test.assertTrue

class EmulatorAppStartupSmokeTest {
    @Test
    fun emulatorAppStartAndStopInitializeAllTabsWithoutLateinitCrashEvenWithUnreachableTelemetry(@TempDir tempRoot: Path) {
        assumeFalse(GraphicsEnvironment.isHeadless(), "Requires a graphical JavaFX session")
        val repo = Path.of(System.getProperty("componentProjectRoot"))
        val home = IntegrationTest().fixture()
        val config = mapOf<String, Any>(
            "schema" to 1,
            "components" to "compoments",
            "httpPort" to 0,
            "executionMode" to RelaxedPeripheralFallback.MODE,
            "firmwareMetadata" to repo.resolve("configurations/jvm/firmware/gfx100s-213.yaml").toString(),
            "firmwareFile" to tempRoot.resolve("unused.dat").toString(),
            "nativeLibrary" to tempRoot.resolve("unused.so").toString(),
            "instructionBudget" to 1000,
            "enabledDevices" to listOf("soc-timer"),
            // Explicitly point enabled telemetry at an unreachable loopback port to prove startup & shutdown never crash/hang
            "telemetry" to mapOf(
                "enabled" to true,
                "endpoint" to "http://127.0.0.1:1",
                "ingestToken" to "unreachable-smoke-token",
                "uploadLogOnExit" to true,
            ),
        )

        EmulatorRuntime(home, config, telemetryEnv = emptyMap()).use { rt ->
            assertNotNull(rt.telemetryPublisher, "Explicitly enabled telemetry should construct publisher")
            rt.telemetryPublisher.start()
            LaunchContext.runtime = rt
            LaunchContext.smokePath = null
            LaunchContext.snapshot = null
            LaunchContext.autoBoot = false
            LaunchContext.paused.set(false)
            LaunchContext.stopRequested.set(false)

            val task = FutureTask {
                I18n.resetToDefault()
                Platform.setImplicitExit(false)
                val app = EmulatorApp()
                val stage = Stage()
                try {
                    app.start(stage)
                    val scene = assertNotNull(stage.scene, "EmulatorApp.start() must attach Scene")
                    val tabPane = scene.root.lookup(".studio-sidebar") as? TabPane
                    assertNotNull(tabPane, "EmulatorApp.start() must create sidebar TabPane")
                    assertEquals(
                        listOf("Scene", "Controls", "Lens & Optics", "Filters", "Audio I/O", "Wi-Fi", "Clock & Perf", "Components"),
                        tabPane.tabs.map { it.text },
                        "Expected exact 8-tab sidebar order without Evidence or Address Dictionary tabs",
                    )

                    // Exercise selecting every tab (0..7) so Scene, Controls+IBIS, Lens, Filters, Audio+Quick, Wi-Fi, Clock & Perf, and Components are proven live
                    for (idx in 0 until tabPane.tabs.size) {
                        tabPane.selectionModel.select(idx)
                        val scroll = assertNotNull(
                            tabPane.tabs[idx].content as? ScrollPane,
                            "Sidebar tab $idx must be wrapped in a ScrollPane",
                        )
                        assertEquals(
                            ScrollPane.ScrollBarPolicy.NEVER,
                            scroll.hbarPolicy,
                            "Sidebar tab $idx must disable horizontal scrollbar",
                        )
                    }
                    // Verify Scene tab hides misplaced Lens Profile shortcut button
                    tabPane.selectionModel.select(0)
                    val sceneContent = (tabPane.tabs[0].content as ScrollPane).content
                    val openLensBtn = sceneContent.lookup("#source-open-lens-btn")
                    assertTrue(
                        openLensBtn == null || (!openLensBtn.isVisible && !openLensBtn.isManaged),
                        "Scene tab must not show a visible Lens Profile button",
                    )
                    // Verify Controls tab contains Orientation/IBIS + Latch/Release card and excludes compact Filter Rack
                    tabPane.selectionModel.select(1)
                    val controlsContent = (tabPane.tabs[1].content as ScrollPane).content
                    assertNotNull(controlsContent.lookup("#controls-latch-release-card"), "Controls tab must contain latch/release card")
                    assertNotNull(controlsContent.lookup("#orientation-accel-enabled"), "Controls tab must contain Orientation/IBIS card")
                    assertTrue(
                        controlsContent.lookup("#filter-compact-quick-uv-pro") == null,
                        "Controls tab must not embed duplicate compact Optical Filter rack",
                    )
                    // Verify Filters tab hosts the detailed Filter Rack
                    tabPane.selectionModel.select(3)
                    val filterContent = (tabPane.tabs[3].content as ScrollPane).content
                    assertNotNull(filterContent.lookup("#optical-filter-detailed-pane"), "Filters tab must host detailed Optical Filter rack")
                    // Verify Audio tab hides self-referential Open Audio Panel button
                    tabPane.selectionModel.select(4)
                    val audioContent = (tabPane.tabs[4].content as ScrollPane).content
                    val openAudioBtn = audioContent.lookup("#quick-open-audio-panel-btn")
                    assertTrue(
                        openAudioBtn == null || (!openAudioBtn.isVisible && !openAudioBtn.isManaged),
                        "Audio tab must not show a self-referential Open Audio Panel button",
                    )
                    // Verify Components tab excludes latch/release card
                    tabPane.selectionModel.select(7)
                    val componentsContent = (tabPane.tabs[7].content as ScrollPane).content
                    assertTrue(
                        componentsContent.lookup("#controls-latch-release-card") == null,
                        "Components tab must stay pure component settings without latch/release controls",
                    )
                    tabPane.selectionModel.select(6)
                    assertNotNull(scene.root.lookup("#emulation-speed-panel"), "Clock & Perf panel must be mounted in sidebar tab 6")
                    assertTrue(scene.root.lookup("#diagnostics-state-text") == null, "Legacy Diagnostics state TextArea must be removed")
                    tabPane.selectionModel.select(1)
                    assertTrue(stage.isShowing, "Main entry stage must be showing after start()")

                    // Verify floating face window binds its owner to the Studio stage (not Stage.getOwner() null)
                    // and that both the titlebar '×' button and WINDOW_CLOSE_REQUEST hide cleanly without NPE.
                    val showRearToggle = assertNotNull(
                        scene.root.lookup("#show-face-rear") as? CheckBox,
                        "Expected #show-face-rear toggle in Controls tab",
                    )
                    showRearToggle.isSelected = true
                    val rearFaceStage = assertNotNull(
                        Window.getWindows().filterIsInstance<Stage>().firstOrNull { it !== stage && it.isShowing },
                        "Expected floating rear face window to open when #show-face-rear is selected",
                    )
                    assertSame(stage, rearFaceStage.owner, "Floating face Stage must bind studio owner stage")
                    val faceCloseBtn = assertNotNull(
                        rearFaceStage.scene.root.lookup(".studio-face-close") as? Button,
                        "Expected .studio-face-close button in floating face window",
                    )
                    faceCloseBtn.fire()
                    assertFalse(rearFaceStage.isShowing, "Clicking floating face '×' button must hide face window cleanly")
                    showRearToggle.isSelected = true
                    assertTrue(rearFaceStage.isShowing, "Re-enabling #show-face-rear must re-show face window")
                    rearFaceStage.onCloseRequest.handle(WindowEvent(rearFaceStage, WindowEvent.WINDOW_CLOSE_REQUEST))
                    assertFalse(rearFaceStage.isShowing, "WINDOW_CLOSE_REQUEST on floating face window must hide cleanly")

                    // Verify GNOME/compact right-window header never overflows horizontally at 380px across EN and zh_CN
                    stage.width = 380.0
                    stage.height = 760.0
                    val headerControlIds = listOf(
                        "header-boot-btn",
                        "header-lens-profile-btn",
                        "header-input-bindings-btn",
                        "header-flash-menu-btn",
                        "header-dump-btn",
                        "theme-body-combo",
                        "theme-ui-combo",
                        "theme-reload-btn",
                        "header-lang-combo",
                    )
                    for (code in listOf(I18n.CODE_EN, I18n.CODE_ZH_CN)) {
                        I18n.setLocale(code)
                        scene.root.applyCss()
                        scene.root.layout()
                        val sceneW = scene.width.takeIf { it > 0.0 } ?: 380.0
                        for (cid in headerControlIds) {
                            val node = assertNotNull(scene.root.lookup("#$cid"), "Missing header control #$cid")
                            val maxX = node.localToScene(node.boundsInLocal).maxX
                            assertTrue(
                                maxX <= sceneW + 1.0,
                                "Header control #$cid overflowed right border in locale '$code': maxX=$maxX > sceneWidth=$sceneW",
                            )
                        }
                    }
                    I18n.resetToDefault()
                } finally {
                    app.stop()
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
        home.toFile().deleteRecursively()
    }

    @Test
    fun emulatorAppStartsCleanlyWithSavedVulkanGraphicsProfileOnOwnerThread(@TempDir tempRoot: Path) {
        assumeFalse(GraphicsEnvironment.isHeadless(), "Requires a graphical JavaFX session")
        val repo = Path.of(System.getProperty("componentProjectRoot"))
        val home = IntegrationTest().fixture()
        try {
            UserProfileStore.save(
                UserProfileStore.defaultPath(home),
                UserProfile(opticsBackend = "vulkan", vulkanDevice = "0"),
            )
            val config = mapOf<String, Any>(
                "schema" to 1,
                "components" to "compoments",
                "httpPort" to 0,
                "executionMode" to RelaxedPeripheralFallback.MODE,
                "firmwareMetadata" to repo.resolve("configurations/jvm/firmware/gfx100s-213.yaml").toString(),
                "firmwareFile" to tempRoot.resolve("unused.dat").toString(),
                "nativeLibrary" to tempRoot.resolve("unused.so").toString(),
                "instructionBudget" to 1000,
                "enabledDevices" to listOf("soc-timer"),
                "telemetry" to mapOf("enabled" to false),
            )
            EmulatorRuntime(home, config, telemetryEnv = emptyMap()).use { rt ->
                assertEquals("vulkan", rt.themeController.profile.opticsBackend)
                assertEquals("0", rt.themeController.profile.vulkanDevice)
                LaunchContext.runtime = rt
                LaunchContext.smokePath = null
                LaunchContext.snapshot = null
                LaunchContext.autoBoot = false
                LaunchContext.paused.set(false)
                LaunchContext.stopRequested.set(false)

                val task = FutureTask {
                    I18n.resetToDefault()
                    Platform.setImplicitExit(false)
                    val app = EmulatorApp()
                    val stage = Stage()
                    try {
                        app.start(stage)
                        assertTrue(stage.isShowing, "Main entry stage must open cleanly with saved Vulkan profile")
                    } finally {
                        app.stop()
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
                // Drain owner queue to ensure the async lens profile patch completed without off-owner failure.
                rt.owner.submit { "drained" }.get(10, TimeUnit.SECONDS)
            }
        } finally {
            home.toFile().deleteRecursively()
        }
    }
}
