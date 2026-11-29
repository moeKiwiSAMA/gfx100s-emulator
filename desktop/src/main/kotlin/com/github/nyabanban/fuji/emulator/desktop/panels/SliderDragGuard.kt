package com.github.nyabanban.fuji.emulator.desktop.panels

import javafx.event.EventTarget
import javafx.geometry.Orientation
import javafx.scene.Node
import javafx.scene.Scene
import javafx.scene.control.Slider
import javafx.scene.input.MouseEvent

/**
 * Workaround for upstream OpenJFX `SliderSkin` crash (`SliderSkin.java:393`):
 * `Cannot invoke "javafx.geometry.Point2D.getX()" because "this.dragStart" is null`.
 *
 * On Linux/GTK (and when a `Slider` transitions state or a press starts on `.track` and drags onto
 * `.thumb`), JavaFX can deliver `MouseEvent.MOUSE_DRAGGED` to a `.thumb` node that did not receive
 * the preceding `MouseEvent.MOUSE_PRESSED`, leaving `SliderSkin.dragStart == null`.
 *
 * Installing this filter on a [Scene] tracks which `.thumb` actually received `MOUSE_PRESSED`.
 * Any unanchored `MOUSE_DRAGGED` targeting a `.thumb` is consumed before `SliderSkin` sees it and
 * translated smoothly into the corresponding [Slider.value] along the slider track.
 */
object SliderDragGuard {
    private const val INSTALLED_PROPERTY_KEY = "fuji.sliderDragGuardInstalled"

    private data class ThumbHit(
        val thumb: Node,
        val slider: Slider,
    )

    fun install(scene: Scene) {
        if (scene.properties[INSTALLED_PROPERTY_KEY] == true) return
        scene.properties[INSTALLED_PROPERTY_KEY] = true

        var pressedThumb: Node? = null
        var syntheticChangingSlider: Slider? = null

        scene.addEventFilter(MouseEvent.MOUSE_PRESSED) { event ->
            val hit = resolveThumbHit(event.target)
            pressedThumb = if (hit != null && !hit.slider.isDisabled) hit.thumb else null
        }

        scene.addEventFilter(MouseEvent.MOUSE_DRAGGED) { event ->
            val hit = resolveThumbHit(event.target) ?: return@addEventFilter
            val (thumbNode, slider) = hit
            if (pressedThumb === thumbNode && !slider.isDisabled) {
                return@addEventFilter
            }
            // Prevent SliderSkin.lambda$initialize$4 from dereferencing null/stale this.dragStart.
            event.consume()
            if (!slider.isDisabled) {
                if (applyScenePositionToSlider(slider, event.sceneX, event.sceneY)) {
                    syntheticChangingSlider = slider
                }
            }
        }

        scene.addEventFilter(MouseEvent.MOUSE_RELEASED) {
            pressedThumb = null
            val active = syntheticChangingSlider
            syntheticChangingSlider = null
            if (active != null && active.isValueChanging) {
                active.isValueChanging = false
            }
        }
    }

    internal fun interpolateSliderValue(
        min: Double,
        max: Double,
        localCoord: Double,
        spanMin: Double,
        spanLength: Double,
        vertical: Boolean = false,
    ): Double? {
        if (!min.isFinite() || !max.isFinite() || max <= min || !localCoord.isFinite() || spanLength <= 1e-6) {
            return null
        }
        val rawFraction = if (vertical) {
            ((spanMin + spanLength) - localCoord) / spanLength
        } else {
            (localCoord - spanMin) / spanLength
        }
        val clampedFraction = rawFraction.coerceIn(0.0, 1.0)
        return (min + clampedFraction * (max - min)).coerceIn(min, max)
    }

    internal fun applyScenePositionToSlider(slider: Slider, sceneX: Double, sceneY: Double): Boolean {
        val track = slider.lookup(".track")?.takeIf {
            it.boundsInLocal.width > 0.0 || it.boundsInLocal.height > 0.0
        }
        val refNode: Node = track ?: slider
        val localPt = refNode.sceneToLocal(sceneX, sceneY) ?: return false
        val bounds = refNode.boundsInLocal
        val vertical = slider.orientation == Orientation.VERTICAL
        val nextValue = interpolateSliderValue(
            min = slider.min,
            max = slider.max,
            localCoord = if (vertical) localPt.y else localPt.x,
            spanMin = if (vertical) bounds.minY else bounds.minX,
            spanLength = if (vertical) bounds.height else bounds.width,
            vertical = vertical,
        ) ?: return false
        if (!slider.isValueChanging) {
            slider.isValueChanging = true
        }
        slider.value = nextValue
        return true
    }

    private fun resolveThumbHit(target: EventTarget?): ThumbHit? {
        var cur: Node? = target as? Node ?: return null
        var thumbNode: Node? = null
        while (cur != null) {
            if (thumbNode == null && cur.styleClass.contains("thumb")) {
                thumbNode = cur
            }
            if (cur is Slider) {
                return if (thumbNode != null) ThumbHit(thumbNode, cur) else null
            }
            cur = cur.parent
        }
        return null
    }
}
