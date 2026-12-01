package com.github.nyabanban.fuji.emulator.api

import org.junit.jupiter.api.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class ArgbFrameBufferPhase8Test {

    @Test
    fun presentInPlaceDefaultZeroCopySwapsAndPreservesIsolation() {
        val w = 160
        val h = 120
        val fb = ArgbFrameBuffer(w, h)
        val out = IntArray(w * h)

        fb.presentInPlace(w, h) { buf -> buf.fill(0xFF112233.toInt()) }
        assertEquals(1L, fb.sequence)
        assertEquals(1L, fb.contentSequence)
        assertEquals(0L, fb.skippedIdenticalFrames)
        assertTrue(fb.copyArgb(out))
        assertEquals(0xFF112233.toInt(), out[0])

        // Second presentation with identical content advances both sequences in O(1) without scanning.
        fb.presentInPlace(w, h, detectIdentical = false) { buf -> buf.fill(0xFF112233.toInt()) }
        assertEquals(2L, fb.sequence)
        assertEquals(2L, fb.contentSequence)
        assertEquals(0L, fb.skippedIdenticalFrames)

        // Third presentation mutates back buffer; previous copy out[] remains untouched.
        fb.presentInPlace(w, h, detectIdentical = false) { buf ->
            buf.fill(0xFF445566.toInt())
            buf[buf.lastIndex] = 0xFFFF0000.toInt()
        }
        assertEquals(0xFF112233.toInt(), out[0])
        val out2 = IntArray(w * h)
        assertTrue(fb.copyArgb(out2))
        assertEquals(0xFF445566.toInt(), out2[0])
        assertEquals(0xFFFF0000.toInt(), out2[out2.lastIndex])
    }

    @Test
    fun presentInPlaceDetectIdenticalAndPartialPresentArgbPreserveExactSemantics() {
        val w = 128
        val h = 96
        val n = w * h
        val fb = ArgbFrameBuffer(w, h)
        val frame = IntArray(n) { i -> 0xFF000000.toInt() or i }

        fb.presentInPlace(w, h, detectIdentical = true) { buf -> frame.copyInto(buf) }
        assertEquals(1L, fb.sequence)
        assertEquals(1L, fb.contentSequence)
        assertEquals(0L, fb.skippedIdenticalFrames)

        // Identical frame is skipped when detectIdentical=true.
        fb.presentInPlace(w, h, detectIdentical = true) { buf -> frame.copyInto(buf) }
        assertEquals(2L, fb.sequence)
        assertEquals(1L, fb.contentSequence)
        assertEquals(1L, fb.skippedIdenticalFrames)

        // Single-pixel change at the very last pixel (outside quick probes) is detected & remembered.
        frame[n - 1] = 0xFFAA5500.toInt()
        fb.presentInPlace(w, h, detectIdentical = true) { buf -> frame.copyInto(buf) }
        assertEquals(3L, fb.sequence)
        assertEquals(2L, fb.contentSequence)
        assertEquals(1L, fb.skippedIdenticalFrames)

        // Repeating change at lastDiffIndex via presentArgb performs partial suffix copy accurately.
        frame[n - 1] = 0xFFBB6611.toInt()
        fb.presentArgb(frame, w, h)
        assertEquals(4L, fb.sequence)
        assertEquals(3L, fb.contentSequence)
        val readback = IntArray(n)
        assertTrue(fb.copyArgb(readback))
        assertContentEquals(frame, readback)
    }
}
