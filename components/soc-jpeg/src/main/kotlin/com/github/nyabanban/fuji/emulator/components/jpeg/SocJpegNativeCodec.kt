package com.github.nyabanban.fuji.emulator.components.jpeg

import com.github.nyabanban.fuji.emulator.api.NativeCodecBridge
import java.lang.foreign.Arena
import java.lang.foreign.FunctionDescriptor
import java.lang.foreign.Linker
import java.lang.foreign.MemorySegment
import java.lang.foreign.SymbolLookup
import java.lang.foreign.ValueLayout
import java.lang.invoke.MethodHandle
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.Paths

/**
 * Component-local discovery & fallback bridge for `libfuji_codec.so` / `fuji_codec.dll`.
 *
 * When `soc-jpeg` is loaded as a staged component JAR inside `<home>/runtime/compoments/` while
 * `:component-api` lives on a separate Gradle/IDE classpath, [NativeCodecBridge.resolveLibraryPath]
 * cannot walk up from its own `codeSource` to `<home>/runtime/native/libfuji_codec.so`.
 *
 * This bridge:
 * 1. Hints `fuji.codec.library` from [SocJpegFactory]'s `codeSource` / [context.directory] before
 *    touching [NativeCodecBridge], so the shared bridge loads cleanly whenever not yet initialized.
 * 2. If [NativeCodecBridge.hasJpeg] is still false (for instance if another caller initialized
 *    [NativeCodecBridge] earlier in the JVM before `soc-jpeg` loaded) and native codecs are not
 *    explicitly disabled, binds `libfuji_codec` directly via Panama FFM using the same C ABI.
 */
internal object SocJpegNativeCodec {
    private const val EXPECTED_ABI_VERSION = 1

    private class LocalHandles(
        @Suppress("unused") val arena: Arena,
        val capabilities: Int,
        val codecFree: MethodHandle,
        val jpegProbeHeader: MethodHandle,
        val jpegDecodeToUyvy: MethodHandle,
        val jpegDecodeToYyuv: MethodHandle?,
        val jpegEncodeUyvyAlloc: MethodHandle,
        val jpegEncodeYyuvAlloc: MethodHandle?,
        val jpegEncodeScaledBgr24: MethodHandle,
    )

    private val loadLock = Any()
    @Volatile private var hintDir: Path? = null
    @Volatile private var hintedProperty = false
    @Volatile private var localAttempted = false
    @Volatile private var localHandles: LocalHandles? = null

    private val callScratch: ThreadLocal<MemorySegment> = ThreadLocal.withInitial {
        Arena.ofAuto().allocate(64L, 8L)
    }

    private fun isDisabledByConfig(): Boolean {
        val prop = System.getProperty("fuji.codec.native")?.trim()?.lowercase()
        if (prop == "false" || prop == "0" || prop == "off") return true
        val env = System.getenv("FUJI_CODEC_NATIVE")?.trim()?.lowercase()
        return env == "false" || env == "0" || env == "off"
    }

    internal fun registerHintDirectory(dir: Path?) {
        if (dir == null) return
        hintDir = dir.toAbsolutePath().normalize()
        hintCodecLibraryPropertyIfUnset()
    }

    internal fun discoverLibraryPath(extraHint: Path? = hintDir): Path? {
        val isWindows = (System.getProperty("os.name") ?: "").lowercase().contains("win")
        val libName = if (isWindows) "fuji_codec.dll" else "libfuji_codec.so"
        val buildSubdir = if (isWindows) "build-win64" else "build-linux"
        val cacheSubdir = if (isWindows) "codec-bridge-win64" else "codec-bridge-linux"

        val candidates = LinkedHashSet<Path>(24)
        fun addWalk(start: Path?, depth: Int) {
            var d = start?.toAbsolutePath()?.normalize()
            if (d != null && Files.isRegularFile(d)) d = d.parent
            repeat(depth) {
                val cur = d ?: return
                candidates.add(cur.resolve("runtime/native/$libName"))
                candidates.add(cur.resolve("native/$libName"))
                candidates.add(cur.resolve(".tools/codec-bridge/$buildSubdir/$libName"))
                candidates.add(cur.resolve(".tools/codec-bridge/build/$libName"))
                candidates.add(cur.resolve("build/codec-bridge/$libName"))
                d = cur.parent
            }
        }
        fun addIfPresent(raw: String?) {
            raw?.trim()?.takeIf { it.isNotEmpty() }?.let { candidates.add(Paths.get(it)) }
        }

        addIfPresent(System.getProperty("fuji.codec.library"))
        addIfPresent(System.getenv("FUJI_CODEC_LIBRARY"))
        if (isWindows) addIfPresent(System.getenv("FUJI_WIN64_CODEC_DLL"))

        addWalk(extraHint, 6)
        System.getProperty("fuji.home")?.trim()?.takeIf { it.isNotEmpty() }?.let { addWalk(Paths.get(it), 3) }
        runCatching {
            val loc = SocJpegFactory::class.java.protectionDomain?.codeSource?.location?.toURI()
            if (loc != null) addWalk(Paths.get(loc), 6)
        }
        addWalk(Paths.get(""), 6)
        candidates.add(Paths.get("/opt/fuji-cache/codec-bridge/$buildSubdir/$libName"))
        candidates.add(Paths.get("/opt/fuji-cache/$cacheSubdir/$libName"))
        candidates.add(Paths.get("/opt/fuji-cache/codec-bridge/$libName"))

        return candidates.firstOrNull { Files.isRegularFile(it) }?.toAbsolutePath()?.normalize()
    }

    private fun hintCodecLibraryPropertyIfUnset() {
        if (hintedProperty || isDisabledByConfig()) return
        if (!System.getProperty("fuji.codec.library").isNullOrBlank()) {
            hintedProperty = true
            return
        }
        val discovered = discoverLibraryPath() ?: return
        hintedProperty = true
        if (System.getProperty("fuji.codec.library").isNullOrBlank()) {
            System.setProperty("fuji.codec.library", discovered.toString())
        }
    }

    private fun ensureLocalHandles(): LocalHandles? {
        localHandles?.let { return it }
        if (isDisabledByConfig()) return null
        if (localAttempted && hintDir == null) return null
        synchronized(loadLock) {
            localHandles?.let { return it }
            val path = discoverLibraryPath()
            if (path == null) {
                if (hintDir == null) localAttempted = true
                return null
            }
            localAttempted = true
            return try {
                val arena = Arena.global()
                val lookup = SymbolLookup.libraryLookup(path, arena)
                val linker = Linker.nativeLinker()
                val abiSym = lookup.find("fuji_codec_abi_version").orElse(null) ?: return null
                val abi = linker.downcallHandle(abiSym, FunctionDescriptor.of(ValueLayout.JAVA_INT)).invokeExact() as Int
                if (abi != EXPECTED_ABI_VERSION) return null
                val caps = linker.downcallHandle(
                    lookup.find("fuji_codec_capabilities").orElseThrow(),
                    FunctionDescriptor.of(ValueLayout.JAVA_INT),
                ).invokeExact() as Int
                val codecFree = linker.downcallHandle(
                    lookup.find("fuji_codec_free").orElseThrow(),
                    FunctionDescriptor.ofVoid(ValueLayout.ADDRESS),
                )
                val jpegProbe = linker.downcallHandle(
                    lookup.find("fuji_jpeg_probe_header").orElseThrow(),
                    FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS,
                    ),
                )
                val jpegDecodeDesc = FunctionDescriptor.of(
                    ValueLayout.JAVA_INT,
                    ValueLayout.ADDRESS,
                    ValueLayout.JAVA_INT,
                    ValueLayout.JAVA_INT,
                    ValueLayout.JAVA_INT,
                    ValueLayout.JAVA_INT,
                    ValueLayout.JAVA_INT,
                    ValueLayout.JAVA_INT,
                    ValueLayout.JAVA_INT,
                    ValueLayout.ADDRESS,
                    ValueLayout.JAVA_INT,
                    ValueLayout.ADDRESS,
                )
                val jpegDecode = linker.downcallHandle(lookup.find("fuji_jpeg_decode_to_uyvy").orElseThrow(), jpegDecodeDesc)
                val jpegDecodeYyuv = lookup.find("fuji_jpeg_decode_to_yyuv").map {
                    linker.downcallHandle(it, jpegDecodeDesc)
                }.orElse(null)
                val jpegEnc422Desc = FunctionDescriptor.of(
                    ValueLayout.JAVA_INT,
                    ValueLayout.ADDRESS,
                    ValueLayout.JAVA_INT,
                    ValueLayout.JAVA_INT,
                    ValueLayout.JAVA_INT,
                    ValueLayout.JAVA_INT,
                    ValueLayout.JAVA_INT,
                    ValueLayout.ADDRESS,
                    ValueLayout.ADDRESS,
                )
                val jpegEncUyvy = linker.downcallHandle(lookup.find("fuji_jpeg_encode_uyvy_alloc").orElseThrow(), jpegEnc422Desc)
                val jpegEncYyuv = lookup.find("fuji_jpeg_encode_yyuv_alloc").map {
                    linker.downcallHandle(it, jpegEnc422Desc)
                }.orElse(null)
                val jpegEncScaledBgr = linker.downcallHandle(
                    lookup.find("fuji_codec_jpeg_encode_scaled_bgr24").orElseThrow(),
                    FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS,
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS,
                    ),
                )
                LocalHandles(
                    arena = arena,
                    capabilities = caps,
                    codecFree = codecFree,
                    jpegProbeHeader = jpegProbe,
                    jpegDecodeToUyvy = jpegDecode,
                    jpegDecodeToYyuv = jpegDecodeYyuv,
                    jpegEncodeUyvyAlloc = jpegEncUyvy,
                    jpegEncodeYyuvAlloc = jpegEncYyuv,
                    jpegEncodeScaledBgr24 = jpegEncScaledBgr,
                ).also { localHandles = it }
            } catch (_: Throwable) {
                null
            }
        }
    }

    val hasJpeg: Boolean
        get() {
            hintCodecLibraryPropertyIfUnset()
            if (NativeCodecBridge.hasJpeg) return true
            val h = ensureLocalHandles() ?: return false
            return (h.capabilities and NativeCodecBridge.CAP_JPEG_ANY) != 0
        }

    fun warnJpegFallbackOnce() {
        NativeCodecBridge.warnJpegFallbackOnce()
    }

    fun jpegProbeHeaderSegment(
        srcJpeg: MemorySegment,
        srcJpegLen: Int,
        downscaleShift: Int,
        cropEnabled: Boolean,
        cropX0: Int,
        cropX1: Int,
        cropY0: Int,
        cropY1: Int,
    ): Pair<Int, NativeCodecBridge.JpegProbe?> {
        hintCodecLibraryPropertyIfUnset()
        if (NativeCodecBridge.hasJpeg) {
            return NativeCodecBridge.jpegProbeHeaderSegment(
                srcJpeg, srcJpegLen, downscaleShift, cropEnabled, cropX0, cropX1, cropY0, cropY1,
            )
        }
        val h = ensureLocalHandles() ?: return NativeCodecBridge.ERR_NO_BACKEND to null
        if ((h.capabilities and NativeCodecBridge.CAP_JPEG_DECODE_ANY) == 0) {
            return NativeCodecBridge.ERR_NO_BACKEND to null
        }
        val metaSeg = callScratch.get()
        val rc = h.jpegProbeHeader.invokeExact(
            srcJpeg, srcJpegLen, downscaleShift, if (cropEnabled) 1 else 0,
            cropX0, cropX1, cropY0, cropY1, metaSeg,
        ) as Int
        if (rc != 0) return rc to null
        return 0 to NativeCodecBridge.JpegProbe(
            srcWidth = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 0L),
            srcHeight = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 1L),
            outWidth = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 2L),
            outHeight = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 3L),
            strideBytes = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 4L),
            totalBytes = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 5L),
            is420 = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 6L) != 0,
        )
    }

    fun jpegDecodeToUyvySegment(
        srcJpeg: MemorySegment,
        srcJpegLen: Int,
        downscaleShift: Int,
        cropEnabled: Boolean,
        cropX0: Int,
        cropX1: Int,
        cropY0: Int,
        cropY1: Int,
        dstUyvy: MemorySegment,
        dstCapacity: Int,
        yyuv422: Boolean,
    ): NativeCodecBridge.JpegDecodeDirectOutcome {
        hintCodecLibraryPropertyIfUnset()
        if (NativeCodecBridge.hasJpeg) {
            return NativeCodecBridge.jpegDecodeToUyvySegment(
                srcJpeg, srcJpegLen, downscaleShift, cropEnabled, cropX0, cropX1, cropY0, cropY1,
                dstUyvy, dstCapacity, yyuv422,
            )
        }
        val h = ensureLocalHandles() ?: return NativeCodecBridge.JpegDecodeDirectOutcome.Error(NativeCodecBridge.ERR_NO_BACKEND)
        if ((h.capabilities and NativeCodecBridge.CAP_JPEG_DECODE_ANY) == 0) {
            return NativeCodecBridge.JpegDecodeDirectOutcome.Error(NativeCodecBridge.ERR_NO_BACKEND)
        }
        val fn = if (yyuv422) (h.jpegDecodeToYyuv ?: return NativeCodecBridge.JpegDecodeDirectOutcome.Error(NativeCodecBridge.ERR_NO_BACKEND)) else h.jpegDecodeToUyvy
        val metaSeg = callScratch.get()
        val rc = fn.invokeExact(
            srcJpeg, srcJpegLen, downscaleShift, if (cropEnabled) 1 else 0,
            cropX0, cropX1, cropY0, cropY1, dstUyvy, dstCapacity, metaSeg,
        ) as Int
        if (rc <= 0) return NativeCodecBridge.JpegDecodeDirectOutcome.Error(rc)
        return NativeCodecBridge.JpegDecodeDirectOutcome.Success(
            bytesWritten = rc,
            outWidth = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 0L),
            outHeight = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 1L),
            strideBytes = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 2L),
            is420 = metaSeg.getAtIndex(ValueLayout.JAVA_INT, 4L) != 0,
        )
    }

    fun jpegEncodeUyvySegmentDirect(
        srcUyvy: MemorySegment,
        width: Int,
        height: Int,
        srcStrideBytes: Int,
        quality: Int,
        maxBytes: Long,
        yyuv422: Boolean,
        directDstWriter: (nativeJpeg: MemorySegment, actualBytes: Int) -> Boolean,
    ): NativeCodecBridge.JpegEncodeSegmentOutcome {
        hintCodecLibraryPropertyIfUnset()
        if (NativeCodecBridge.hasJpeg) {
            return NativeCodecBridge.jpegEncodeUyvySegmentDirect(
                srcUyvy, width, height, srcStrideBytes, quality, maxBytes, yyuv422, directDstWriter,
            )
        }
        val h = ensureLocalHandles() ?: return NativeCodecBridge.JpegEncodeSegmentOutcome.Error(NativeCodecBridge.ERR_NO_BACKEND)
        if ((h.capabilities and NativeCodecBridge.CAP_JPEG_ANY) == 0) {
            return NativeCodecBridge.JpegEncodeSegmentOutcome.Error(NativeCodecBridge.ERR_NO_BACKEND)
        }
        val fn = if (yyuv422) (h.jpegEncodeYyuvAlloc ?: return NativeCodecBridge.JpegEncodeSegmentOutcome.Error(NativeCodecBridge.ERR_NO_BACKEND)) else h.jpegEncodeUyvyAlloc
        val cappedMax = if (maxBytes <= 0L) 0 else maxBytes.coerceAtMost(Int.MAX_VALUE.toLong()).toInt()
        val scratch = callScratch.get()
        val outBufPtr = scratch.asSlice(32L, ValueLayout.ADDRESS.byteSize())
        val outActualPtr = scratch.asSlice(40L, ValueLayout.JAVA_INT.byteSize())
        outBufPtr.set(ValueLayout.ADDRESS, 0L, MemorySegment.NULL)
        outActualPtr.set(ValueLayout.JAVA_INT, 0L, 0)
        val rc = fn.invokeExact(
            srcUyvy, width, height, srcStrideBytes, quality, cappedMax, outBufPtr, outActualPtr,
        ) as Int
        val nativePtr = outBufPtr.get(ValueLayout.ADDRESS, 0L)
        return try {
            when {
                rc > 0 && nativePtr != MemorySegment.NULL -> {
                    val nativeSlice = nativePtr.reinterpret(rc.toLong())
                    if (directDstWriter(nativeSlice, rc)) {
                        NativeCodecBridge.JpegEncodeSegmentOutcome.DirectWritten(rc)
                    } else {
                        val out = ByteArray(rc)
                        MemorySegment.copy(nativeSlice, ValueLayout.JAVA_BYTE, 0L, out, 0, rc)
                        NativeCodecBridge.JpegEncodeSegmentOutcome.HeapBytes(out)
                    }
                }
                rc == NativeCodecBridge.ERR_OVERFLOW ->
                    NativeCodecBridge.JpegEncodeSegmentOutcome.Overflow(outActualPtr.get(ValueLayout.JAVA_INT, 0L))
                else -> NativeCodecBridge.JpegEncodeSegmentOutcome.Error(rc)
            }
        } finally {
            if (nativePtr != MemorySegment.NULL) {
                h.codecFree.invokeExact(nativePtr)
            }
        }
    }

    fun jpegProbeHeader(
        jpegBytes: ByteArray,
        downscaleShift: Int,
        cropEnabled: Boolean,
        cropX0: Int,
        cropX1: Int,
        cropY0: Int,
        cropY1: Int,
    ): Pair<Int, NativeCodecBridge.JpegProbe?> {
        hintCodecLibraryPropertyIfUnset()
        if (NativeCodecBridge.hasJpeg) {
            return NativeCodecBridge.jpegProbeHeader(
                jpegBytes, downscaleShift, cropEnabled, cropX0, cropX1, cropY0, cropY1,
            )
        }
        Arena.ofConfined().use { arena ->
            val srcSeg = arena.allocate(jpegBytes.size.toLong())
            MemorySegment.copy(jpegBytes, 0, srcSeg, ValueLayout.JAVA_BYTE, 0L, jpegBytes.size)
            return jpegProbeHeaderSegment(srcSeg, jpegBytes.size, downscaleShift, cropEnabled, cropX0, cropX1, cropY0, cropY1)
        }
    }

    fun jpegDecodeToUyvy(
        jpegBytes: ByteArray,
        downscaleShift: Int,
        cropEnabled: Boolean,
        cropX0: Int,
        cropX1: Int,
        cropY0: Int,
        cropY1: Int,
        expectedTotalBytes: Int,
        yyuv422: Boolean,
    ): NativeCodecBridge.JpegDecodeOutcome {
        hintCodecLibraryPropertyIfUnset()
        if (NativeCodecBridge.hasJpeg) {
            return NativeCodecBridge.jpegDecodeToUyvy(
                jpegBytes, downscaleShift, cropEnabled, cropX0, cropX1, cropY0, cropY1, expectedTotalBytes, yyuv422,
            )
        }
        Arena.ofConfined().use { arena ->
            val srcSeg = arena.allocate(jpegBytes.size.toLong())
            MemorySegment.copy(jpegBytes, 0, srcSeg, ValueLayout.JAVA_BYTE, 0L, jpegBytes.size)
            val dstSeg = arena.allocate(expectedTotalBytes.toLong())
            return when (
                val res = jpegDecodeToUyvySegment(
                    srcSeg, jpegBytes.size, downscaleShift, cropEnabled, cropX0, cropX1, cropY0, cropY1,
                    dstSeg, expectedTotalBytes, yyuv422,
                )
            ) {
                is NativeCodecBridge.JpegDecodeDirectOutcome.Success -> {
                    val out = ByteArray(res.bytesWritten)
                    MemorySegment.copy(dstSeg, ValueLayout.JAVA_BYTE, 0L, out, 0, res.bytesWritten)
                    NativeCodecBridge.JpegDecodeOutcome.Success(
                        uyvyBytes = out,
                        outWidth = res.outWidth,
                        outHeight = res.outHeight,
                        strideBytes = res.strideBytes,
                        is420 = res.is420,
                    )
                }
                is NativeCodecBridge.JpegDecodeDirectOutcome.Error ->
                    NativeCodecBridge.JpegDecodeOutcome.Error(res.code)
            }
        }
    }

    fun jpegEncodeUyvy(
        uyvyBytes: ByteArray,
        width: Int,
        height: Int,
        srcStrideBytes: Int,
        quality: Int,
        maxBytes: Long,
        yyuv422: Boolean,
    ): NativeCodecBridge.JpegEncodeOutcome {
        hintCodecLibraryPropertyIfUnset()
        if (NativeCodecBridge.hasJpeg) {
            return NativeCodecBridge.jpegEncodeUyvy(
                uyvyBytes, width, height, srcStrideBytes, quality, maxBytes, yyuv422,
            )
        }
        val copyLen = minOf(uyvyBytes.size.toLong(), (height - 1).toLong() * srcStrideBytes.toLong() + width.toLong() * 2L).toInt()
        Arena.ofConfined().use { arena ->
            val srcSeg = arena.allocate(copyLen.toLong())
            MemorySegment.copy(uyvyBytes, 0, srcSeg, ValueLayout.JAVA_BYTE, 0L, copyLen)
            return when (
                val res = jpegEncodeUyvySegmentDirect(
                    srcSeg, width, height, srcStrideBytes, quality, maxBytes, yyuv422,
                ) { _, _ -> false }
            ) {
                is NativeCodecBridge.JpegEncodeSegmentOutcome.HeapBytes ->
                    NativeCodecBridge.JpegEncodeOutcome.Success(res.jpegBytes)
                is NativeCodecBridge.JpegEncodeSegmentOutcome.Overflow ->
                    NativeCodecBridge.JpegEncodeOutcome.Overflow(res.actualBytes)
                is NativeCodecBridge.JpegEncodeSegmentOutcome.Error ->
                    NativeCodecBridge.JpegEncodeOutcome.Error(res.code)
                is NativeCodecBridge.JpegEncodeSegmentOutcome.DirectWritten ->
                    NativeCodecBridge.JpegEncodeOutcome.Error(NativeCodecBridge.ERR_CODEC)
            }
        }
    }

    fun jpegEncodeScaledBgr24(
        srcBgr: ByteArray,
        srcWidth: Int,
        srcHeight: Int,
        cropX: Int,
        cropY: Int,
        cropWidth: Int,
        cropHeight: Int,
        dstWidth: Int,
        dstHeight: Int,
        quality: Int,
        maxBytes: Long,
    ): NativeCodecBridge.JpegEncodeOutcome {
        hintCodecLibraryPropertyIfUnset()
        if (NativeCodecBridge.hasJpeg) {
            return NativeCodecBridge.jpegEncodeScaledBgr24(
                srcBgr, srcWidth, srcHeight, cropX, cropY, cropWidth, cropHeight, dstWidth, dstHeight, quality, maxBytes,
            )
        }
        val h = ensureLocalHandles() ?: return NativeCodecBridge.JpegEncodeOutcome.Error(NativeCodecBridge.ERR_NO_BACKEND)
        if ((h.capabilities and NativeCodecBridge.CAP_JPEG_ANY) == 0) {
            return NativeCodecBridge.JpegEncodeOutcome.Error(NativeCodecBridge.ERR_NO_BACKEND)
        }
        val srcBytesNeeded = srcWidth.toLong() * srcHeight.toLong() * 3L
        if (srcBytesNeeded <= 0L || srcBytesNeeded > srcBgr.size.toLong() || srcBytesNeeded > Int.MAX_VALUE.toLong()) {
            return NativeCodecBridge.JpegEncodeOutcome.Error(NativeCodecBridge.ERR_INVALID_ARGS)
        }
        val estDst = (dstWidth.toLong() * dstHeight.toLong() / 3L).coerceIn(1024L * 1024L, 64L * 1024L * 1024L)
        val initialDst = if (maxBytes in 1L..64L * 1024L * 1024L) minOf(estDst, maxBytes) else estDst
        Arena.ofConfined().use { arena ->
            val srcSeg = arena.allocate(srcBytesNeeded, 16L)
            MemorySegment.copy(srcBgr, 0, srcSeg, ValueLayout.JAVA_BYTE, 0L, srcBytesNeeded.toInt())
            var dstCap = initialDst.coerceAtMost(Int.MAX_VALUE.toLong()).toInt()
            var dstSeg = arena.allocate(dstCap.toLong(), 16L)
            val outLenSeg = arena.allocate(ValueLayout.JAVA_INT, 1L)
            var rc = h.jpegEncodeScaledBgr24.invokeExact(
                srcSeg, srcWidth, srcHeight, cropX, cropY, cropWidth, cropHeight,
                dstWidth, dstHeight, quality, dstSeg, dstCap, outLenSeg,
            ) as Int
            if (rc == NativeCodecBridge.ERR_OVERFLOW) {
                val actual = outLenSeg.get(ValueLayout.JAVA_INT, 0L)
                if (maxBytes > 0L && actual.toLong() > maxBytes) {
                    return NativeCodecBridge.JpegEncodeOutcome.Overflow(actual)
                }
                if (actual > dstCap) {
                    dstCap = actual + 65536
                    dstSeg = arena.allocate(dstCap.toLong(), 16L)
                    rc = h.jpegEncodeScaledBgr24.invokeExact(
                        srcSeg, srcWidth, srcHeight, cropX, cropY, cropWidth, cropHeight,
                        dstWidth, dstHeight, quality, dstSeg, dstCap, outLenSeg,
                    ) as Int
                }
            }
            if (rc == NativeCodecBridge.ERR_OVERFLOW) {
                return NativeCodecBridge.JpegEncodeOutcome.Overflow(outLenSeg.get(ValueLayout.JAVA_INT, 0L))
            }
            if (rc <= 0) return NativeCodecBridge.JpegEncodeOutcome.Error(rc)
            if (maxBytes > 0L && rc.toLong() > maxBytes) {
                return NativeCodecBridge.JpegEncodeOutcome.Overflow(rc)
            }
            val out = ByteArray(rc)
            MemorySegment.copy(dstSeg, ValueLayout.JAVA_BYTE, 0L, out, 0, rc)
            return NativeCodecBridge.JpegEncodeOutcome.Success(out)
        }
    }
}
