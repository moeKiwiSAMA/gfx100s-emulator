package com.github.nyabanban.fuji.emulator.api

/** Presentation and copies never share mutable arrays across threads; supports optional async scanout fence hook. */
class ArgbFrameBuffer(override val width: Int, override val height: Int) : DisplayPort {
    private val lock = Any()
    private val pixelCount = Math.multiplyExact(width, height)
    private var pixels = IntArray(pixelCount)
    private var backPixels: IntArray? = null
    private var lastDiffIndex = 0
    private val probeIndices: IntArray = run {
        if (pixelCount <= 0) {
            IntArray(0)
        } else {
            val midRow = height ushr 1
            val q1Row = height ushr 2
            val q3Row = (height * 3) ushr 2
            val topHudRow = (height / 16).coerceIn(0, height - 1)
            val botHudRow = (height - 1 - height / 16).coerceIn(0, height - 1)
            val midCol = width ushr 1
            val t1Col = width / 3
            val t2Col = (width * 2) / 3
            val leftCol = (width / 12).coerceIn(0, width - 1)
            val rightCol = (width - 1 - width / 12).coerceIn(0, width - 1)
            intArrayOf(
                midRow * width + midCol,
                q1Row * width + midCol,
                q3Row * width + midCol,
                midRow * width + t1Col,
                midRow * width + t2Col,
                topHudRow * width + leftCol,
                topHudRow * width + rightCol,
                botHudRow * width + midCol,
                botHudRow * width + leftCol,
            )
        }
    }
    @Volatile
    var beforeCopyHook: (() -> Unit)? = null
    @Volatile
    override var sequence = 0L
        private set
    @Volatile
    override var contentSequence = 0L
        private set
    @Volatile
    override var skippedIdenticalFrames = 0L
        private set
    override fun copyArgb(target: IntArray): Boolean {
        beforeCopyHook?.invoke()
        synchronized(lock) {
            require(target.size == pixels.size)
            if (sequence == 0L) return false
            pixels.copyInto(target); return true
        }
    }
    override fun copyLatestArgbNonBlocking(target: IntArray): Boolean {
        synchronized(lock) {
            require(target.size == pixels.size)
            if (sequence == 0L) return false
            pixels.copyInto(target); return true
        }
    }
    private fun findQuickMismatch(a: IntArray, b: IntArray): Int {
        val last = lastDiffIndex
        if (last in a.indices && a[last] != b[last]) return last
        for (idx in probeIndices) {
            if (a[idx] != b[idx]) {
                lastDiffIndex = idx
                return idx
            }
        }
        return -1
    }
    override fun presentArgb(pixels: IntArray, width: Int, height: Int) {
        synchronized(lock) {
            require(width == this.width && height == this.height && pixels.size == this.pixels.size)
            val dst = this.pixels
            if (sequence > 0L) {
                val quickDiff = findQuickMismatch(dst, pixels)
                if (quickDiff < 0) {
                    val diff = java.util.Arrays.mismatch(dst, pixels)
                    if (diff < 0) {
                        sequence++
                        skippedIdenticalFrames++
                        return
                    }
                    lastDiffIndex = diff
                    pixels.copyInto(dst, diff, diff, pixels.size)
                    sequence++
                    contentSequence++
                    return
                }
            }
            pixels.copyInto(dst)
            sequence++
            contentSequence++
        }
    }
    /**
     * Zero-copy double-buffered presentation: invokes [writer] outside the display lock with a
     * reusable scratch buffer of size `width * height`, then atomically swaps front/back buffers.
     *
     * When [detectIdentical] is `false` (default for high-rate LCDC scanouts), skips full-buffer
     * pixel comparison and performs a pure O(1) pointer swap. When `true`, preserves exact
     * `skippedIdenticalFrames` / unchanged `contentSequence` semantics.
     */
    fun presentInPlace(width: Int, height: Int, detectIdentical: Boolean = false, writer: (IntArray) -> Unit) {
        require(width == this.width && height == this.height)
        val scratch = synchronized(lock) {
            val recycled = backPixels
            backPixels = null
            recycled ?: IntArray(pixelCount)
        }
        var committed = false
        try {
            writer(scratch)
            synchronized(lock) {
                if (detectIdentical && sequence > 0L) {
                    val dst = this.pixels
                    val quickDiff = findQuickMismatch(dst, scratch)
                    if (quickDiff < 0) {
                        val diff = java.util.Arrays.mismatch(dst, scratch)
                        if (diff < 0) {
                            sequence++
                            skippedIdenticalFrames++
                            backPixels = scratch
                            committed = true
                            return
                        }
                        lastDiffIndex = diff
                    }
                }
                val old = this.pixels
                this.pixels = scratch
                backPixels = old
                sequence++
                contentSequence++
                committed = true
            }
        } finally {
            if (!committed) {
                synchronized(lock) {
                    if (backPixels == null) backPixels = scratch
                }
            }
        }
    }
    fun saveSnapshot(): Map<String, Any?> {
        beforeCopyHook?.invoke()
        synchronized(lock) {
            val encoded = if (sequence == 0L) null else {
                val bytes = java.nio.ByteBuffer.allocate(pixels.size * 4).order(java.nio.ByteOrder.LITTLE_ENDIAN)
                bytes.asIntBuffer().put(pixels)
                java.util.Base64.getEncoder().encodeToString(bytes.array())
            }
            return linkedMapOf(
                "schema" to 1,
                "width" to width,
                "height" to height,
                "sequence" to sequence,
                "pixelsBase64" to encoded,
            )
        }
    }
    fun restoreSnapshot(data: Map<*, *>) {
        beforeCopyHook?.invoke()
        synchronized(lock) {
            require((data["schema"] as? Number)?.toInt() == 1) { "Unsupported ArgbFrameBuffer snapshot schema" }
            require((data["width"] as? Number)?.toInt() == width && (data["height"] as? Number)?.toInt() == height) {
                "ArgbFrameBuffer dimensions differ"
            }
            val nextSequence = (data["sequence"] as? Number)?.toLong() ?: error("Missing ArgbFrameBuffer sequence")
            require(nextSequence >= 0L) { "Negative ArgbFrameBuffer sequence" }
            val encoded = data["pixelsBase64"] as? String
            if (nextSequence == 0L) {
                require(encoded == null) { "Zero-sequence ArgbFrameBuffer must not carry pixel payload" }
                pixels.fill(0)
                sequence = 0L
                contentSequence = 0L
                skippedIdenticalFrames = 0L
                lastDiffIndex = 0
            } else {
                require(encoded != null) { "Non-zero ArgbFrameBuffer snapshot requires pixel payload" }
                val raw = java.util.Base64.getDecoder().decode(encoded)
                require(raw.size == pixels.size * 4) { "ArgbFrameBuffer pixel byte length mismatch" }
                java.nio.ByteBuffer.wrap(raw).order(java.nio.ByteOrder.LITTLE_ENDIAN).asIntBuffer().get(pixels)
                sequence = nextSequence
                contentSequence = nextSequence
                skippedIdenticalFrames = 0L
                lastDiffIndex = 0
            }
        }
    }
}
