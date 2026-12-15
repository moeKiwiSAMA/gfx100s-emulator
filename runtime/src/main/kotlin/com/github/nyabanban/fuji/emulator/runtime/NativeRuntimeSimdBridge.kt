package com.github.nyabanban.fuji.emulator.runtime

import java.io.File
import java.lang.foreign.Arena
import java.lang.foreign.FunctionDescriptor
import java.lang.foreign.Linker
import java.lang.foreign.MemorySegment
import java.lang.foreign.SymbolLookup
import java.lang.foreign.ValueLayout
import java.lang.invoke.MethodHandle
import java.nio.file.Path

/**
 * Zero-copy Panama FFM bridge in `:runtime` to the Phase 3 movie-pipeline kernels in
 * `libfuji_isp_simd.so` / `fuji_isp_simd.dll`:
 * - `fuji_isp_pack_movie_tiles_yyuv422_to_y0l2` (RESZ 0xFFF7E000 movie tile packer)
 * - `fuji_isp_scale_face_preview_1024x576_to_640x360` (UniResz 0xFFF7F000 face preview scaler)
 * - `fuji_isp_face_integrals_yyuv422` (Face 0xFFF7C000 4x4 integral table builder)
 *
 * Gracefully falls back to Kotlin when the native library or symbol is unavailable or disabled via
 * `-Dfuji.isp.simd=false` / `FUJI_ISP_SIMD=0`.
 */
object NativeRuntimeSimdBridge {
    private val libraryArena = Arena.global()
    private val loadLock = Any()

    @Volatile private var attemptedLoad = false
    @Volatile private var packMovieTilesHandle: MethodHandle? = null
    @Volatile private var unpackMovieTilesHandle: MethodHandle? = null
    @Volatile private var scaleMovieTilesHandle: MethodHandle? = null
    @Volatile private var scaleYyuv422BilinearHandle: MethodHandle? = null
    @Volatile private var scaleFacePreviewHandle: MethodHandle? = null
    @Volatile private var faceIntegralsHandle: MethodHandle? = null
    @Volatile private var faceDetectCandidatesHandle: MethodHandle? = null
    @Volatile internal var forceDisabled: Boolean = false

    internal val isPackMovieTilesAvailable: Boolean
        get() = !forceDisabled && ensureLoaded() && packMovieTilesHandle != null

    internal val isUnpackMovieTilesAvailable: Boolean
        get() = !forceDisabled && ensureLoaded() && unpackMovieTilesHandle != null

    internal val isScaleMovieTilesAvailable: Boolean
        get() = !forceDisabled && ensureLoaded() && scaleMovieTilesHandle != null

    internal val isScaleYyuv422Available: Boolean
        get() = !forceDisabled && ensureLoaded() && scaleYyuv422BilinearHandle != null

    internal val isScaleFacePreviewAvailable: Boolean
        get() = !forceDisabled && ensureLoaded() && scaleFacePreviewHandle != null

    internal val isFaceIntegralsAvailable: Boolean
        get() = !forceDisabled && ensureLoaded() && faceIntegralsHandle != null

    internal val isFaceDetectCandidatesAvailable: Boolean
        get() = !forceDisabled && ensureLoaded() && faceDetectCandidatesHandle != null

    val isAvailable: Boolean
        get() = !forceDisabled && ensureLoaded() &&
            (packMovieTilesHandle != null || unpackMovieTilesHandle != null || scaleMovieTilesHandle != null ||
                scaleYyuv422BilinearHandle != null || scaleFacePreviewHandle != null || faceIntegralsHandle != null)

    fun ensureLoaded(hintDir: Path? = null): Boolean {
        if (packMovieTilesHandle != null || scaleFacePreviewHandle != null || faceIntegralsHandle != null) {
            return !forceDisabled
        }
        if (attemptedLoad && hintDir == null) return false
        val disabledByEnv = System.getenv("FUJI_ISP_SIMD")?.equals("0", ignoreCase = true) == true ||
            System.getenv("FUJI_ISP_SIMD")?.equals("false", ignoreCase = true) == true
        val disabledByProp = System.getProperty("fuji.isp.simd")?.equals("false", ignoreCase = true) == true
        if (disabledByEnv || disabledByProp) {
            attemptedLoad = true
            return false
        }
        synchronized(loadLock) {
            if (packMovieTilesHandle != null || scaleFacePreviewHandle != null || faceIntegralsHandle != null) {
                return !forceDisabled
            }
            val candidate = discoverLibraryPath(hintDir)
            if (candidate == null) {
                if (hintDir == null) attemptedLoad = true
                return false
            }
            attemptedLoad = true
            try {
                val lib = SymbolLookup.libraryLookup(candidate, libraryArena)
                val linker = Linker.nativeLinker()
                val critical = Linker.Option.critical(true)

                val hAbi = linker.downcallHandle(
                    lib.find("fuji_isp_simd_abi_version").orElseThrow(),
                    FunctionDescriptor.of(ValueLayout.JAVA_INT),
                )
                if ((hAbi.invokeExact() as Int) != 1) return false

                packMovieTilesHandle = lib.find("fuji_isp_pack_movie_tiles_yyuv422_to_y0l2").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // src
                            ValueLayout.ADDRESS, // dst
                            ValueLayout.JAVA_INT, // src_stride
                            ValueLayout.JAVA_INT, // dst_stride
                            ValueLayout.JAVA_INT, // crop_x
                            ValueLayout.JAVA_INT, // crop_w
                            ValueLayout.JAVA_INT, // crop_h
                            ValueLayout.JAVA_INT, // width
                            ValueLayout.JAVA_INT, // height
                            ValueLayout.JAVA_INT, // threads
                        ),
                        critical,
                    )
                }
                unpackMovieTilesHandle = lib.find("fuji_isp_unpack_movie_tiles_y0l2_to_yyuv422").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // src
                            ValueLayout.ADDRESS, // dst
                            ValueLayout.JAVA_INT, // src_stride
                            ValueLayout.JAVA_INT, // dst_stride
                            ValueLayout.JAVA_INT, // first_tile_row
                            ValueLayout.JAVA_INT, // crop_x
                            ValueLayout.JAVA_INT, // crop_y
                            ValueLayout.JAVA_INT, // crop_w
                            ValueLayout.JAVA_INT, // crop_h
                            ValueLayout.JAVA_INT, // width
                            ValueLayout.JAVA_INT, // height
                            ValueLayout.JAVA_INT, // threads
                        ),
                        critical,
                    )
                }
                scaleMovieTilesHandle = lib.find("fuji_isp_scale_movie_tiles_y0l2_to_y0l2").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // src
                            ValueLayout.ADDRESS, // dst
                            ValueLayout.JAVA_INT, // src_stride
                            ValueLayout.JAVA_INT, // dst_stride
                            ValueLayout.JAVA_INT, // crop_x
                            ValueLayout.JAVA_INT, // crop_y
                            ValueLayout.JAVA_INT, // crop_w
                            ValueLayout.JAVA_INT, // crop_h
                            ValueLayout.JAVA_INT, // width
                            ValueLayout.JAVA_INT, // height
                            ValueLayout.JAVA_INT, // threads
                        ),
                        critical,
                    )
                }
                scaleYyuv422BilinearHandle = lib.find("fuji_isp_scale_yyuv422_bilinear_mt").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // src
                            ValueLayout.JAVA_LONG, // src_len
                            ValueLayout.ADDRESS, // dst
                            ValueLayout.JAVA_INT, // src_stride
                            ValueLayout.JAVA_INT, // dst_stride
                            ValueLayout.JAVA_INT, // crop_x
                            ValueLayout.JAVA_INT, // crop_y
                            ValueLayout.JAVA_INT, // crop_w
                            ValueLayout.JAVA_INT, // crop_h
                            ValueLayout.JAVA_INT, // effective_crop_w
                            ValueLayout.JAVA_INT, // dst_w
                            ValueLayout.JAVA_INT, // dst_h
                            ValueLayout.JAVA_INT, // step_x
                            ValueLayout.JAVA_INT, // step_y
                            ValueLayout.JAVA_INT, // mode
                            ValueLayout.JAVA_INT, // threads
                        ),
                        critical,
                    )
                }
                scaleFacePreviewHandle = lib.find("fuji_isp_scale_face_preview_1024x576_to_640x360").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // src
                            ValueLayout.JAVA_INT, // src_stride
                            ValueLayout.ADDRESS, // dst
                            ValueLayout.JAVA_INT, // yyuv422_out
                            ValueLayout.JAVA_INT, // threads
                        ),
                        critical,
                    )
                }
                faceIntegralsHandle = lib.find("fuji_isp_face_integrals_yyuv422").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // frame
                            ValueLayout.JAVA_INT, // frame_len
                            ValueLayout.JAVA_INT, // width
                            ValueLayout.JAVA_INT, // height
                            ValueLayout.JAVA_INT, // stride_bytes
                            ValueLayout.ADDRESS, // skin_norm_lut
                            ValueLayout.ADDRESS, // skin_high_lut
                            ValueLayout.ADDRESS, // luma_w_lut
                            ValueLayout.ADDRESS, // out_int_y
                            ValueLayout.ADDRESS, // out_int_y2
                            ValueLayout.ADDRESS, // out_int_skin
                            ValueLayout.ADDRESS, // out_active_bounds
                        ),
                        critical,
                    )
                }
                faceDetectCandidatesHandle = lib.find("fuji_isp_face_detect_candidates_yyuv422").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // frame
                            ValueLayout.JAVA_INT, // frame_len
                            ValueLayout.JAVA_INT, // width
                            ValueLayout.JAVA_INT, // height
                            ValueLayout.JAVA_INT, // stride_bytes
                            ValueLayout.ADDRESS, // skin_norm_lut
                            ValueLayout.ADDRESS, // skin_high_lut
                            ValueLayout.ADDRESS, // luma_w_lut
                            ValueLayout.ADDRESS, // half_size_q7
                            ValueLayout.JAVA_INT, // scale_count
                            ValueLayout.JAVA_INT, // scale_enable_mask
                            ValueLayout.ADDRESS, // out_active_bounds
                            ValueLayout.ADDRESS, // out_cand_geom
                            ValueLayout.ADDRESS, // out_cand_meta
                            ValueLayout.ADDRESS, // out_cand_scores
                            ValueLayout.JAVA_INT, // max_candidates
                        ),
                        critical,
                    )
                }
                return !forceDisabled && (packMovieTilesHandle != null || scaleFacePreviewHandle != null || faceIntegralsHandle != null || faceDetectCandidatesHandle != null)
            } catch (_: Throwable) {
                return false
            }
        }
    }

    internal fun discoverLibraryPath(hintDir: Path? = null): Path? {
        val explicit = System.getProperty("fuji.isp.simd.library")?.takeIf { it.isNotBlank() }
            ?: System.getenv("FUJI_ISP_SIMD_LIBRARY")?.takeIf { it.isNotBlank() }
        if (explicit != null) {
            val f = File(explicit)
            if (f.isFile) return f.toPath()
        }
        val isWindows = System.getProperty("os.name").orEmpty().lowercase().contains("win")
        val libName = if (isWindows) "fuji_isp_simd.dll" else "libfuji_isp_simd.so"
        val buildSubdir = if (isWindows) "build-win64" else "build-linux"
        val candidates = ArrayList<File>()
        fun addWalk(start: File?, depth: Int) {
            var d = start?.absoluteFile
            repeat(depth) {
                if (d != null) {
                    candidates.add(File(d, "runtime/native/$libName"))
                    candidates.add(File(d, "native/$libName"))
                    candidates.add(File(d, ".tools/isp-simd/$buildSubdir/$libName"))
                    candidates.add(File(d, ".tools/isp-simd/$libName"))
                    d = d.parentFile
                }
            }
        }
        if (hintDir != null) addWalk(hintDir.toFile(), 6)
        System.getProperty("fuji.home")?.trim()?.takeIf { it.isNotEmpty() }?.let { addWalk(File(it), 2) }
        runCatching {
            val loc = NativeRuntimeSimdBridge::class.java.protectionDomain?.codeSource?.location?.toURI()
            if (loc != null) {
                val f = File(loc)
                addWalk(if (f.isFile) f.parentFile else f, 5)
            }
        }
        addWalk(File(System.getProperty("user.dir") ?: "."), 5)
        candidates.add(File("/opt/fuji-cache/isp-simd/$buildSubdir/$libName"))
        candidates.add(File("/opt/fuji-cache/isp-simd/$libName"))
        return candidates.firstOrNull { it.isFile }?.toPath()
    }

    internal fun packMovieTilesDirect(
        src: MemorySegment,
        dst: MemorySegment,
        srcStride: Int,
        dstStride: Int,
        cropX: Int,
        cropW: Int,
        cropH: Int,
        width: Int,
        height: Int,
        threads: Int = 0,
    ): Boolean {
        if (forceDisabled || !ensureLoaded()) return false
        val h = packMovieTilesHandle ?: return false
        return try {
            (h.invokeExact(src, dst, srcStride, dstStride, cropX, cropW, cropH, width, height, threads) as Int) == 0
        } catch (_: Throwable) {
            false
        }
    }

    internal fun unpackMovieTilesDirect(
        src: MemorySegment,
        dst: MemorySegment,
        srcStride: Int,
        dstStride: Int,
        firstTileRow: Int,
        cropX: Int,
        cropY: Int,
        cropW: Int,
        cropH: Int,
        width: Int,
        height: Int,
        threads: Int = 0,
    ): Boolean {
        if (forceDisabled || !ensureLoaded()) return false
        val h = unpackMovieTilesHandle ?: return false
        return try {
            (h.invokeExact(src, dst, srcStride, dstStride, firstTileRow, cropX, cropY, cropW, cropH, width, height, threads) as Int) == 0
        } catch (_: Throwable) {
            false
        }
    }

    internal fun scaleMovieTilesDirect(
        src: MemorySegment,
        dst: MemorySegment,
        srcStride: Int,
        dstStride: Int,
        cropX: Int,
        cropY: Int,
        cropW: Int,
        cropH: Int,
        width: Int,
        height: Int,
        threads: Int = 0,
    ): Boolean {
        if (forceDisabled || !ensureLoaded()) return false
        val h = scaleMovieTilesHandle ?: return false
        return try {
            (h.invokeExact(src, dst, srcStride, dstStride, cropX, cropY, cropW, cropH, width, height, threads) as Int) == 0
        } catch (_: Throwable) {
            false
        }
    }

    internal fun scaleYyuv422Direct(
        src: MemorySegment,
        srcLen: Long,
        dst: MemorySegment,
        srcStride: Int,
        dstStride: Int,
        cropX: Int,
        cropY: Int,
        cropW: Int,
        cropH: Int,
        effectiveCropW: Int,
        dstW: Int,
        dstH: Int,
        stepX: Int,
        stepY: Int,
        nearestMode: Boolean,
        threads: Int = 0,
    ): Boolean {
        if (forceDisabled || !ensureLoaded()) return false
        val h = scaleYyuv422BilinearHandle ?: return false
        return try {
            (
                h.invokeExact(
                    src,
                    srcLen,
                    dst,
                    srcStride,
                    dstStride,
                    cropX,
                    cropY,
                    cropW,
                    cropH,
                    effectiveCropW,
                    dstW,
                    dstH,
                    stepX,
                    stepY,
                    if (nearestMode) 1 else 0,
                    threads,
                ) as Int
                ) == 0
        } catch (_: Throwable) {
            false
        }
    }

    internal fun scaleFacePreviewDirect(
        src: MemorySegment,
        srcStride: Int,
        dst: MemorySegment,
        yyuv422Out: Boolean,
        threads: Int = 0,
    ): Boolean {
        if (forceDisabled || !ensureLoaded()) return false
        val h = scaleFacePreviewHandle ?: return false
        return try {
            (h.invokeExact(src, srcStride, dst, if (yyuv422Out) 1 else 0, threads) as Int) == 0
        } catch (_: Throwable) {
            false
        }
    }

    internal fun faceIntegralsYyuv422(
        frame: MemorySegment,
        frameLen: Int,
        width: Int,
        height: Int,
        strideBytes: Int,
        skinNormLut: FloatArray,
        skinHighLut: FloatArray,
        lumaWLut: FloatArray,
        outIntY: DoubleArray,
        outIntY2: DoubleArray,
        outIntSkin: DoubleArray,
        outActiveBounds: IntArray,
    ): Int {
        if (forceDisabled || !ensureLoaded()) return -1
        val h = faceIntegralsHandle ?: return -1
        return try {
            h.invokeExact(
                frame,
                frameLen,
                width,
                height,
                strideBytes,
                MemorySegment.ofArray(skinNormLut),
                MemorySegment.ofArray(skinHighLut),
                MemorySegment.ofArray(lumaWLut),
                MemorySegment.ofArray(outIntY),
                MemorySegment.ofArray(outIntY2),
                MemorySegment.ofArray(outIntSkin),
                MemorySegment.ofArray(outActiveBounds),
            ) as Int
        } catch (_: Throwable) {
            -1
        }
    }

    internal fun faceDetectCandidatesYyuv422(
        frame: MemorySegment,
        frameLen: Int,
        width: Int,
        height: Int,
        strideBytes: Int,
        skinNormLut: FloatArray,
        skinHighLut: FloatArray,
        lumaWLut: FloatArray,
        halfSizeQ7: IntArray,
        scaleEnableMask: Int,
        outActiveBounds: IntArray,
        outCandGeom: FloatArray,
        outCandMeta: IntArray,
        outCandScores: DoubleArray,
        maxCandidates: Int,
    ): Int {
        if (forceDisabled || !ensureLoaded()) return -1
        val h = faceDetectCandidatesHandle ?: return -1
        return try {
            h.invokeExact(
                frame,
                frameLen,
                width,
                height,
                strideBytes,
                MemorySegment.ofArray(skinNormLut),
                MemorySegment.ofArray(skinHighLut),
                MemorySegment.ofArray(lumaWLut),
                MemorySegment.ofArray(halfSizeQ7),
                halfSizeQ7.size,
                scaleEnableMask,
                MemorySegment.ofArray(outActiveBounds),
                MemorySegment.ofArray(outCandGeom),
                MemorySegment.ofArray(outCandMeta),
                MemorySegment.ofArray(outCandScores),
                maxCandidates,
            ) as Int
        } catch (_: Throwable) {
            -1
        }
    }
}
