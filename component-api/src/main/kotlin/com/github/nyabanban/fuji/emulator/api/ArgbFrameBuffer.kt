package com.github.nyabanban.fuji.emulator.api

/** Presentation and copies never share mutable arrays across threads; supports optional async scanout fence hook. */
class ArgbFrameBuffer(override val width: Int, override val height: Int) : DisplayPort {
    private val lock = Any()
    private val pixels = IntArray(Math.multiplyExact(width, height))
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
    override fun presentArgb(pixels: IntArray, width: Int, height: Int) {
        synchronized(lock) {
            require(width == this.width && height == this.height && pixels.size == this.pixels.size)
            val dst = this.pixels
            if (sequence > 0L) {
                // O(1) active-picture quick-probe before full-frame Arrays.equals: rejects animated
                // frames (including letterboxed 16:9 movie frames with 96 static black top rows) in
                // ~5 ns while preserving 100% exact skip-on-identical semantics when all probes match.
                val midRow = height ushr 1
                val q1Row = height ushr 2
                val q3Row = (height * 3) ushr 2
                val midCol = width ushr 1
                val t1Col = width / 3
                val t2Col = (width * 2) / 3
                val p0 = midRow * width + midCol
                val p1 = q1Row * width + midCol
                val p2 = q3Row * width + midCol
                val p3 = midRow * width + t1Col
                val p4 = midRow * width + t2Col
                if (
                    dst[p0] == pixels[p0] &&
                    dst[p1] == pixels[p1] &&
                    dst[p2] == pixels[p2] &&
                    dst[p3] == pixels[p3] &&
                    dst[p4] == pixels[p4] &&
                    java.util.Arrays.equals(dst, pixels)
                ) {
                    sequence++
                    skippedIdenticalFrames++
                    return
                }
            }
            pixels.copyInto(dst)
            sequence++
            contentSequence++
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
            } else {
                require(encoded != null) { "Non-zero ArgbFrameBuffer snapshot requires pixel payload" }
                val raw = java.util.Base64.getDecoder().decode(encoded)
                require(raw.size == pixels.size * 4) { "ArgbFrameBuffer pixel byte length mismatch" }
                java.nio.ByteBuffer.wrap(raw).order(java.nio.ByteOrder.LITTLE_ENDIAN).asIntBuffer().get(pixels)
                sequence = nextSequence
                contentSequence = nextSequence
                skippedIdenticalFrames = 0L
            }
        }
    }
}
