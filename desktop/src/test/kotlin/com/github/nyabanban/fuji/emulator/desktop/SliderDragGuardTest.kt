package com.github.nyabanban.fuji.emulator.desktop

import com.github.nyabanban.fuji.emulator.desktop.panels.SliderDragGuard
import javafx.application.Platform
import javafx.event.Event
import javafx.geometry.Orientation
import javafx.scene.Scene
import javafx.scene.control.Slider
import javafx.scene.input.MouseButton
import javafx.scene.input.MouseEvent
import javafx.scene.input.PickResult
import javafx.scene.layout.StackPane
import org.junit.jupiter.api.Assumptions.assumeFalse
import org.junit.jupiter.api.Test
import java.awt.GraphicsEnvironment
import java.util.concurrent.CountDownLatch
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

class SliderDragGuardTest {
    @Test
    fun interpolateSliderValueHandlesHorizontalVerticalClampingAndDegenerateBoundsHeadlessly() {
        // Horizontal 0.10x..4.00x track [10..210] (width = 200)
        assertEquals(0.10, assertNotNull(SliderDragGuard.interpolateSliderValue(0.10, 4.00, -50.0, 10.0, 200.0)), 1e-6)
        assertEquals(2.05, assertNotNull(SliderDragGuard.interpolateSliderValue(0.10, 4.00, 110.0, 10.0, 200.0)), 1e-6)
        assertEquals(4.00, assertNotNull(SliderDragGuard.interpolateSliderValue(0.10, 4.00, 500.0, 10.0, 200.0)), 1e-6)

        // Vertical 0..100 track [0..200] where y=200 is min (0) and y=0 is max (100)
        assertEquals(0.0, assertNotNull(SliderDragGuard.interpolateSliderValue(0.0, 100.0, 200.0, 0.0, 200.0, vertical = true)), 1e-6)
        assertEquals(75.0, assertNotNull(SliderDragGuard.interpolateSliderValue(0.0, 100.0, 50.0, 0.0, 200.0, vertical = true)), 1e-6)
        assertEquals(100.0, assertNotNull(SliderDragGuard.interpolateSliderValue(0.0, 100.0, -10.0, 0.0, 200.0, vertical = true)), 1e-6)

        // Degenerate spans or inverted min/max return null safely without NaN
        assertNull(SliderDragGuard.interpolateSliderValue(0.10, 4.00, 50.0, 0.0, 0.0))
        assertNull(SliderDragGuard.interpolateSliderValue(4.00, 0.10, 50.0, 0.0, 100.0))
        assertNull(SliderDragGuard.interpolateSliderValue(0.10, 4.00, Double.NaN, 0.0, 100.0))
    }

    private fun ensureFxToolkit(): Boolean {
        if (GraphicsEnvironment.isHeadless()) return false
        val latch = CountDownLatch(1)
        try {
            Platform.startup { latch.countDown() }
            latch.await(10, TimeUnit.SECONDS)
        } catch (_: IllegalStateException) {
            // Toolkit already started
        }
        return true
    }

    @Test
    fun unanchoredMouseDraggedOnSliderThumbUpdatesValueWithoutNullPointerException() {
        assumeFalse(GraphicsEnvironment.isHeadless(), "Requires display server for JavaFX Scene/Skin")
        assertTrue(ensureFxToolkit())

        val task = FutureTask {
            val slider = Slider(0.10, 4.00, 1.00).apply {
                prefWidth = 280.0
                minWidth = 280.0
                maxWidth = 280.0
            }
            val root = StackPane(slider)
            val scene = Scene(root, 320.0, 80.0)
            SliderDragGuard.install(scene)
            // Calling install twice must be idempotent.
            SliderDragGuard.install(scene)

            root.applyCss()
            root.layout()

            val thumb = assertNotNull(slider.lookup(".thumb"), "SliderSkin must materialize .thumb node")
            val track = assertNotNull(slider.lookup(".track"), "SliderSkin must materialize .track node")
            val trackSceneBounds = track.localToScene(track.boundsInLocal)
            val targetSceneX = trackSceneBounds.minX + trackSceneBounds.width * 0.75
            val targetSceneY = trackSceneBounds.centerY
            val thumbLocal = thumb.sceneToLocal(targetSceneX, targetSceneY)

            // Dispatch MOUSE_DRAGGED directly to .thumb WITHOUT any preceding MOUSE_PRESSED on .thumb:
            // without SliderDragGuard, OpenJFX SliderSkin.lambda$initialize$4 throws NPE on null dragStart!
            val dragEvent = MouseEvent(
                thumb,
                thumb,
                MouseEvent.MOUSE_DRAGGED,
                thumbLocal.x,
                thumbLocal.y,
                targetSceneX,
                targetSceneY,
                MouseButton.PRIMARY,
                1,
                false,
                false,
                false,
                false,
                true,
                false,
                false,
                false,
                false,
                false,
                PickResult(thumb, targetSceneX, targetSceneY),
            )
            Event.fireEvent(thumb, dragEvent)
            assertTrue(slider.isValueChanging, "Synthetic guarded thumb drag must mark isValueChanging=true")
            assertEquals(0.10 + 0.75 * (4.00 - 0.10), slider.value, 0.08)

            val releaseEvent = MouseEvent(
                thumb,
                thumb,
                MouseEvent.MOUSE_RELEASED,
                thumbLocal.x,
                thumbLocal.y,
                targetSceneX,
                targetSceneY,
                MouseButton.PRIMARY,
                1,
                false,
                false,
                false,
                false,
                false,
                false,
                false,
                false,
                false,
                false,
                PickResult(thumb, targetSceneX, targetSceneY),
            )
            Event.fireEvent(thumb, releaseEvent)
            assertFalse(slider.isValueChanging, "MOUSE_RELEASED must clear synthetic isValueChanging")

            // Vertical slider coverage as well
            val vSlider = Slider(0.0, 100.0, 50.0).apply {
                orientation = Orientation.VERTICAL
                prefHeight = 200.0
                minHeight = 200.0
                maxHeight = 200.0
            }
            root.children.setAll(vSlider)
            root.applyCss()
            root.layout()
            val vTrack = assertNotNull(vSlider.lookup(".track")).localToScene(vSlider.lookup(".track").boundsInLocal)
            assertTrue(
                SliderDragGuard.applyScenePositionToSlider(
                    vSlider,
                    vTrack.centerX,
                    vTrack.maxY - vTrack.height * 0.80,
                ),
            )
            assertEquals(80.0, vSlider.value, 2.0)
        }
        Platform.runLater(task)
        task.get(15, TimeUnit.SECONDS)
    }
}
