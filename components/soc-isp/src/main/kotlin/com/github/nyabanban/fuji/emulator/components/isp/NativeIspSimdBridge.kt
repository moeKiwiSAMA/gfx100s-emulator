package com.github.nyabanban.fuji.emulator.components.isp

import java.io.File
import java.lang.foreign.Arena
import java.lang.foreign.FunctionDescriptor
import java.lang.foreign.Linker
import java.lang.foreign.MemorySegment
import java.lang.foreign.SymbolLookup
import java.lang.foreign.ValueLayout
import java.lang.invoke.MethodHandle
import java.nio.file.Path
import java.util.logging.Logger

/**
 * Zero-copy Panama FFM bridge to `libfuji_isp_simd.so` / `fuji_isp_simd.dll`
 * (`tools/native/isp-simd/fuji_isp_simd.c`).
 *
 * Accelerates the CPU ISP live-view and still-capture pipeline with multi-threaded
 * runtime-dispatched AVX-512 / AVX2+FMA / SSE2 / Scalar row-strip kernels:
 * - Bayer RGGB 8/16-bit demosaic + Q10 WB gain + 3x3 CCM
 * - 1D 4096-entry RGB Tone LUT + optional 16x16x16 3D FilmSim LUT (trilinear)
 * - Direct UYVY422 / YYUV422 / NV16 / NV12 output packing
 * - Fused 5-tap HPF Focus Peaking + single-pass 256-bin Y/R/G/B histogram + AF contrast
 *
 * Gracefully falls back when the native library is absent or disabled via
 * `-Dfuji.isp.simd=false` or `FUJI_ISP_SIMD=0`.
 */
object NativeIspSimdBridge {
    private val log = Logger.getLogger(NativeIspSimdBridge::class.java.name)

    const val ABI_VERSION = 1

    const val FLAG_HAS_CCM = 1 shl 0
    const val FLAG_HAS_YUV_MAT = 1 shl 1
    const val FLAG_MONO_MODE = 1 shl 2
    const val FLAG_PEAKING = 1 shl 3
    const val FLAG_HAS_LUT3D = 1 shl 4
    const val FLAG_YYUV422 = 1 shl 5
    const val FLAG_AF_CONTRAST = 1 shl 6
    const val FLAG_BLACK_LEVEL_SHIFT = 16
    const val FLAG_BLACK_LEVEL_MASK = 0x0FFF0000

    private val libraryArena = Arena.global()
    private val loadLock = Any()
    @Volatile private var lookup: SymbolLookup? = null
    @Volatile private var demosaicMtHandle: MethodHandle? = null
    @Volatile private var mveSampleY0l2Handle: MethodHandle? = null
    @Volatile private var mveEncodeH264Y0l2Handle: MethodHandle? = null
    @Volatile private var mveEncodeHevcY0l2Handle: MethodHandle? = null
    @Volatile private var mveWriteRunsHandle: MethodHandle? = null
    @Volatile private var mvePackDecodedY0l2Handle: MethodHandle? = null
    @Volatile private var copyStrided2dHandle: MethodHandle? = null
    @Volatile private var copyStrided2dExHandle: MethodHandle? = null
    @Volatile private var packReccMovieStripHandle: MethodHandle? = null
    @Volatile private var bayerAeCdafHistHandle: MethodHandle? = null
    @Volatile private var upscaleBayerStripHandle: MethodHandle? = null
    @Volatile private var upscaleYyuv422StripHandle: MethodHandle? = null
    @Volatile private var retchResampleHandle: MethodHandle? = null
    @Volatile private var hasSse41Handle: MethodHandle? = null
    @Volatile private var simdLevelHandle: MethodHandle? = null
    @Volatile private var defaultThreadsHandle: MethodHandle? = null
    @Volatile private var backendNameHandle: MethodHandle? = null

    @Volatile var loadedLibraryPath: String? = null
        private set
    @Volatile var lastLoadError: String? = null
        private set
    @Volatile var abiVersion: Int = 0
        private set
    @Volatile var simdLevel: Int = 0
        private set
    @Volatile var defaultThreads: Int = 1
        private set
    @Volatile var backendName: String = "kotlin-fallback"
        private set

    @Volatile
    internal var forceDisabled: Boolean = false

    val isAvailable: Boolean
        get() = !forceDisabled && demosaicMtHandle != null

    init {
        ensureLoaded(null)
    }

    /**
     * Attempts to load `libfuji_isp_simd.so` / `fuji_isp_simd.dll` if not yet loaded,
     * optionally probing ancestors of [hintDir] (e.g. component or emulator home directory).
     */
    fun ensureLoaded(hintDir: Path? = null): Boolean {
        if (demosaicMtHandle != null) return !forceDisabled
        val disabledByEnv = System.getenv("FUJI_ISP_SIMD")?.equals("0", ignoreCase = true) == true ||
            System.getenv("FUJI_ISP_SIMD")?.equals("false", ignoreCase = true) == true
        val disabledByProp = System.getProperty("fuji.isp.simd")?.equals("false", ignoreCase = true) == true
        if (disabledByEnv || disabledByProp) {
            lastLoadError = "Disabled via fuji.isp.simd / FUJI_ISP_SIMD"
            return false
        }
        synchronized(loadLock) {
            if (demosaicMtHandle != null) return !forceDisabled
            val candidate = discoverLibraryPath(hintDir)
            if (candidate == null) {
                lastLoadError = "libfuji_isp_simd not found in search paths"
                return false
            }
            try {
                val lib = SymbolLookup.libraryLookup(candidate, libraryArena)
                val linker = Linker.nativeLinker()
                val critical = Linker.Option.critical(true)

                val hAbi = linker.downcallHandle(
                    lib.find("fuji_isp_simd_abi_version").orElseThrow(),
                    FunctionDescriptor.of(ValueLayout.JAVA_INT),
                )
                val resolvedAbi = (hAbi.invokeExact() as Int)
                if (resolvedAbi != ABI_VERSION) {
                    lastLoadError = "ABI version mismatch: expected=$ABI_VERSION actual=$resolvedAbi path=$candidate"
                    log.warning("[FALLBACK][isp-simd] $lastLoadError")
                    return false
                }
                val hLevel = linker.downcallHandle(
                    lib.find("fuji_isp_simd_level").orElseThrow(),
                    FunctionDescriptor.of(ValueLayout.JAVA_INT),
                )
                val hThreads = linker.downcallHandle(
                    lib.find("fuji_isp_simd_default_threads").orElseThrow(),
                    FunctionDescriptor.of(ValueLayout.JAVA_INT),
                )
                val hBackend = linker.downcallHandle(
                    lib.find("fuji_isp_simd_backend_name").orElseThrow(),
                    FunctionDescriptor.of(ValueLayout.ADDRESS),
                )
                val hDemosaic = linker.downcallHandle(
                    lib.find("fuji_isp_demosaic_yuv_mt").orElseThrow(),
                    FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, // raw
                        ValueLayout.ADDRESS, // y_or_uyvy_dst
                        ValueLayout.ADDRESS, // uv_dst
                        ValueLayout.ADDRESS, // src_x_map
                        ValueLayout.ADDRESS, // ccm
                        ValueLayout.ADDRESS, // lut_r
                        ValueLayout.ADDRESS, // lut_g
                        ValueLayout.ADDRESS, // lut_b
                        ValueLayout.ADDRESS, // lut3d_16
                        ValueLayout.ADDRESS, // yuv_mat
                        ValueLayout.ADDRESS, // hist_yrgb
                        ValueLayout.ADDRESS, // out_af_contrast
                        ValueLayout.ADDRESS, // cfg
                    ),
                    critical,
                )
                val hMveSampleY0l2 = lib.find("fuji_mve_sample_macroblocks_y0l2").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // page_ptrs
                            ValueLayout.JAVA_INT, // page_count
                            ValueLayout.JAVA_INT, // va_base_off
                            ValueLayout.JAVA_INT, // width
                            ValueLayout.JAVA_INT, // height
                            ValueLayout.JAVA_INT, // stride
                            ValueLayout.ADDRESS, // out_y
                            ValueLayout.ADDRESS, // out_cb
                            ValueLayout.ADDRESS, // out_cr
                            ValueLayout.ADDRESS, // out_detail
                        ),
                        critical,
                    )
                }
                val hMveEncodeH264Y0l2 = lib.find("fuji_mve_encode_h264_slice_y0l2").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // cfg
                            ValueLayout.ADDRESS, // mb_y
                            ValueLayout.ADDRESS, // mb_cb
                            ValueLayout.ADDRESS, // mb_cr
                            ValueLayout.ADDRESS, // luma4x4
                            ValueLayout.ADDRESS, // prev_y
                            ValueLayout.ADDRESS, // prev_cb
                            ValueLayout.ADDRESS, // prev_cr
                            ValueLayout.ADDRESS, // prev_detail
                            ValueLayout.ADDRESS, // prev_edges
                            ValueLayout.ADDRESS, // prev_chroma_edges
                            ValueLayout.ADDRESS, // prev_pcm_offsets
                            ValueLayout.ADDRESS, // prev_pcm_slab
                            ValueLayout.ADDRESS, // cur_edges
                            ValueLayout.ADDRESS, // cur_chroma_edges
                            ValueLayout.ADDRESS, // cur_pcm_offsets
                            ValueLayout.ADDRESS, // cur_pcm_slab
                            ValueLayout.ADDRESS, // out_cur_pcm_used
                            ValueLayout.ADDRESS, // y0l2_page_ptrs
                            ValueLayout.ADDRESS, // out_nal
                        ),
                        critical,
                    )
                }
                val hMveEncodeHevcY0l2 = lib.find("fuji_mve_encode_hevc_slice_y0l2").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // cfg
                            ValueLayout.ADDRESS, // mb_y
                            ValueLayout.ADDRESS, // mb_cb
                            ValueLayout.ADDRESS, // mb_cr
                            ValueLayout.ADDRESS, // fine_luma
                            ValueLayout.ADDRESS, // prev_y
                            ValueLayout.ADDRESS, // prev_cb
                            ValueLayout.ADDRESS, // prev_cr
                            ValueLayout.ADDRESS, // prev_fine
                            ValueLayout.ADDRESS, // prev_borders
                            ValueLayout.ADDRESS, // prev_pcm_offsets
                            ValueLayout.ADDRESS, // prev_pcm_slab
                            ValueLayout.ADDRESS, // cur_borders
                            ValueLayout.ADDRESS, // cur_pcm_offsets
                            ValueLayout.ADDRESS, // cur_pcm_slab
                            ValueLayout.ADDRESS, // out_cur_pcm_used
                            ValueLayout.ADDRESS, // y0l2_page_ptrs
                            ValueLayout.ADDRESS, // out_nal
                        ),
                        critical,
                    )
                }
                val hMveWriteRuns = lib.find("fuji_mve_write_runs").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS,  // src
                            ValueLayout.JAVA_INT, // len
                            ValueLayout.ADDRESS,  // run_ptrs
                            ValueLayout.ADDRESS,  // run_lens
                            ValueLayout.JAVA_INT, // run_count
                        ),
                        critical,
                    )
                }
                val hCopyStrided2d = lib.find("fuji_isp_copy_strided_2d").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS,  // src
                            ValueLayout.ADDRESS,  // dst
                            ValueLayout.JAVA_INT, // row_bytes
                            ValueLayout.JAVA_INT, // stride
                            ValueLayout.JAVA_INT, // height
                        ),
                        critical,
                    )
                }
                val hCopyStrided2dEx = lib.find("fuji_isp_copy_strided_2d_ex").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS,  // src
                            ValueLayout.JAVA_INT, // src_stride
                            ValueLayout.ADDRESS,  // dst
                            ValueLayout.JAVA_INT, // dst_stride
                            ValueLayout.JAVA_INT, // row_bytes
                            ValueLayout.JAVA_INT, // height
                            ValueLayout.JAVA_INT, // swizzle_mode
                        ),
                        critical,
                    )
                }
                val hPackReccMovieStrip = lib.find("fuji_isp_pack_recc_movie_strip").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS,  // src
                            ValueLayout.ADDRESS,  // dst
                            ValueLayout.JAVA_INT, // src_w
                            ValueLayout.JAVA_INT, // src_h
                            ValueLayout.JAVA_INT, // src_stride
                            ValueLayout.JAVA_INT, // src_is_yyuv422
                            ValueLayout.JAVA_INT, // width
                            ValueLayout.JAVA_INT, // frame_height
                            ValueLayout.JAVA_INT, // first_row
                            ValueLayout.JAVA_INT, // rows
                            ValueLayout.JAVA_INT, // output_rows
                            ValueLayout.JAVA_INT, // dst_stride
                            ValueLayout.JAVA_INT, // threads
                        ),
                        critical,
                    )
                }
                val hMvePackDecodedY0l2 = lib.find("fuji_mve_pack_decoded_y0l2").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS,  // yuv
                            ValueLayout.JAVA_INT, // bit_depth
                            ValueLayout.JAVA_INT, // width
                            ValueLayout.JAVA_INT, // height
                            ValueLayout.ADDRESS,  // dst_page_ptrs
                            ValueLayout.JAVA_INT, // dst_page_count
                            ValueLayout.JAVA_INT, // dst_va_base_off
                            ValueLayout.JAVA_INT, // dst_stride
                        ),
                        critical,
                    )
                }
                val hBayerAeCdafHist = lib.find("fuji_isp_bayer_ae_cdaf_hist_mt").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // raw
                            ValueLayout.ADDRESS, // ae_cfg
                            ValueLayout.ADDRESS, // out_cell_sum_r
                            ValueLayout.ADDRESS, // out_cell_sum_g1
                            ValueLayout.ADDRESS, // out_cell_sum_g2
                            ValueLayout.ADDRESS, // out_cell_sum_b
                            ValueLayout.ADDRESS, // out_cell_count
                            ValueLayout.ADDRESS, // out_hist_rggb
                            ValueLayout.ADDRESS, // af_cfg
                            ValueLayout.ADDRESS, // af_rects
                            ValueLayout.ADDRESS, // out_af_max_g
                            ValueLayout.ADDRESS, // out_af_sum_g
                            ValueLayout.ADDRESS, // out_af_cnt_g
                            ValueLayout.ADDRESS, // out_af_edge
                            ValueLayout.ADDRESS, // out_af_bands
                        ),
                        critical,
                    )
                }
                val hUpscaleBayerStrip = lib.find("fuji_isp_upscale_bayer_strip_mt").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS,  // src
                            ValueLayout.JAVA_INT, // src_w
                            ValueLayout.JAVA_INT, // src_h
                            ValueLayout.JAVA_INT, // is_16bit
                            ValueLayout.JAVA_INT, // crop_x
                            ValueLayout.JAVA_INT, // crop_y
                            ValueLayout.JAVA_INT, // crop_w
                            ValueLayout.JAVA_INT, // crop_h
                            ValueLayout.ADDRESS,  // dst
                            ValueLayout.JAVA_INT, // dst_w
                            ValueLayout.JAVA_INT, // frame_h
                            ValueLayout.JAVA_INT, // first_row
                            ValueLayout.JAVA_INT, // rows
                            ValueLayout.JAVA_INT, // dst_stride
                            ValueLayout.JAVA_INT, // dst_bits
                            ValueLayout.JAVA_INT, // threads
                        ),
                        critical,
                    )
                }
                val hUpscaleYyuv422Strip = lib.find("fuji_isp_upscale_yyuv422_strip_mt").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS,  // src
                            ValueLayout.JAVA_INT, // src_w
                            ValueLayout.JAVA_INT, // src_h
                            ValueLayout.JAVA_INT, // src_stride
                            ValueLayout.JAVA_INT, // crop_off_x
                            ValueLayout.JAVA_INT, // crop_off_y
                            ValueLayout.JAVA_INT, // crop_w
                            ValueLayout.JAVA_INT, // crop_h
                            ValueLayout.ADDRESS,  // dst
                            ValueLayout.JAVA_INT, // dst_w
                            ValueLayout.JAVA_INT, // dst_h
                            ValueLayout.JAVA_INT, // dst_stride
                            ValueLayout.JAVA_INT, // first_row
                            ValueLayout.JAVA_INT, // frame_h
                            ValueLayout.JAVA_INT, // threads
                        ),
                        critical,
                    )
                }
                val hRetchResample = lib.find("fuji_isp_retch_resample_mt").orElse(null)?.let { sym ->
                    linker.downcallHandle(
                        sym,
                        FunctionDescriptor.of(
                            ValueLayout.JAVA_INT,
                            ValueLayout.ADDRESS, // src
                            ValueLayout.ADDRESS, // dst
                            ValueLayout.JAVA_INT, // tiled
                            ValueLayout.JAVA_INT, // src_w
                            ValueLayout.JAVA_INT, // src_h
                            ValueLayout.JAVA_INT, // src_stride
                            ValueLayout.JAVA_INT, // dst_w
                            ValueLayout.JAVA_INT, // dst_h
                            ValueLayout.JAVA_INT, // dst_stride
                            ValueLayout.JAVA_LONG, // origin_x
                            ValueLayout.JAVA_LONG, // origin_y
                            ValueLayout.JAVA_LONG, // step_x
                            ValueLayout.JAVA_LONG, // step_y
                            ValueLayout.JAVA_INT, // threads
                        ),
                        critical,
                    )
                }
                val hHasSse41 = lib.find("fuji_isp_simd_has_sse41").orElse(null)?.let { sym ->
                    linker.downcallHandle(sym, FunctionDescriptor.of(ValueLayout.JAVA_INT))
                }
                val resolvedLevel = (hLevel.invokeExact() as Int)
                val resolvedThreads = (hThreads.invokeExact() as Int)
                val namePtr = hBackend.invokeExact() as MemorySegment
                val resolvedBackend = if (namePtr != MemorySegment.NULL) {
                    namePtr.reinterpret(64L).getString(0L)
                } else {
                    "native-isp-simd"
                }
                loadedLibraryPath = candidate.toAbsolutePath().toString()
                lastLoadError = null
                lookup = lib
                abiVersion = resolvedAbi
                simdLevel = resolvedLevel
                defaultThreads = resolvedThreads
                backendName = resolvedBackend
                simdLevelHandle = hLevel
                defaultThreadsHandle = hThreads
                backendNameHandle = hBackend
                mveSampleY0l2Handle = hMveSampleY0l2
                mveEncodeH264Y0l2Handle = hMveEncodeH264Y0l2
                mveEncodeHevcY0l2Handle = hMveEncodeHevcY0l2
                mveWriteRunsHandle = hMveWriteRuns
                mvePackDecodedY0l2Handle = hMvePackDecodedY0l2
                copyStrided2dHandle = hCopyStrided2d
                copyStrided2dExHandle = hCopyStrided2dEx
                packReccMovieStripHandle = hPackReccMovieStrip
                bayerAeCdafHistHandle = hBayerAeCdafHist
                upscaleBayerStripHandle = hUpscaleBayerStrip
                upscaleYyuv422StripHandle = hUpscaleYyuv422Strip
                retchResampleHandle = hRetchResample
                hasSse41Handle = hHasSse41
                demosaicMtHandle = hDemosaic
                return !forceDisabled
            } catch (t: Throwable) {
                lastLoadError = "${t.javaClass.simpleName}: ${t.message} ($candidate)"
                log.warning("[FALLBACK][isp-simd] Failed to load native ISP SIMD library ($candidate): ${t.javaClass.simpleName}: ${t.message}")
                return false
            }
        }
    }

    private fun discoverLibraryPath(hintDir: Path? = null): Path? {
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
        if (hintDir != null) {
            addWalk(hintDir.toFile(), 6)
        }
        System.getProperty("fuji.home")?.trim()?.takeIf { it.isNotEmpty() }?.let { home ->
            addWalk(File(home), 2)
        }
        runCatching {
            val loc = NativeIspSimdBridge::class.java.protectionDomain?.codeSource?.location?.toURI()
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

    /**
     * Executes the multi-threaded AVX-512 / AVX2+FMA / SSE2 / Scalar ISP demosaic pipeline
     * directly on JVM primitive arrays via zero-copy `Linker.Option.critical(true)`.
     *
     * @return `>= 0` (number of focus-peaking stamped pixels) on success, `< 0` if unavailable or invalid.
     */
    fun demosaicYuvMt(
        raw: ByteArray,
        yOrUyvyDst: ByteArray,
        uvDst: ByteArray?,
        srcXMap: IntArray,
        ccm: IntArray?,
        lutR: IntArray,
        lutG: IntArray,
        lutB: IntArray,
        lut3d16: FloatArray? = null,
        yuvMat: IntArray? = null,
        histYrgb: IntArray? = null,
        outAfContrast: LongArray? = null,
        cfg: IntArray,
    ): Int = demosaicYuvMtDirect(
        raw = raw,
        yOrUyvyDst = MemorySegment.ofArray(yOrUyvyDst),
        uvDst = if (uvDst != null) MemorySegment.ofArray(uvDst) else MemorySegment.NULL,
        srcXMap = srcXMap,
        ccm = ccm,
        lutR = lutR,
        lutG = lutG,
        lutB = lutB,
        lut3d16 = lut3d16,
        yuvMat = yuvMat,
        histYrgb = histYrgb,
        outAfContrast = outAfContrast,
        cfg = cfg,
    )

    /**
     * Direct off-heap destination overload writing demosaiced YUV straight into guest RAM
     * [MemorySegment] slices (e.g. [com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort.sliceDirect])
     * with zero intermediate `ByteArray` copy.
     */
    fun demosaicYuvMtDirect(
        raw: ByteArray,
        yOrUyvyDst: MemorySegment,
        uvDst: MemorySegment,
        srcXMap: IntArray,
        ccm: IntArray?,
        lutR: IntArray,
        lutG: IntArray,
        lutB: IntArray,
        lut3d16: FloatArray? = null,
        yuvMat: IntArray? = null,
        histYrgb: IntArray? = null,
        outAfContrast: LongArray? = null,
        cfg: IntArray,
    ): Int {
        val h = demosaicMtHandle
        if (forceDisabled || h == null || cfg.size < 20) return -1
        return try {
            h.invokeExact(
                MemorySegment.ofArray(raw),
                yOrUyvyDst,
                uvDst,
                MemorySegment.ofArray(srcXMap),
                if (ccm != null) MemorySegment.ofArray(ccm) else MemorySegment.NULL,
                MemorySegment.ofArray(lutR),
                MemorySegment.ofArray(lutG),
                MemorySegment.ofArray(lutB),
                if (lut3d16 != null) MemorySegment.ofArray(lut3d16) else MemorySegment.NULL,
                if (yuvMat != null) MemorySegment.ofArray(yuvMat) else MemorySegment.NULL,
                if (histYrgb != null) MemorySegment.ofArray(histYrgb) else MemorySegment.NULL,
                if (outAfContrast != null && outAfContrast.isNotEmpty()) MemorySegment.ofArray(outAfContrast) else MemorySegment.NULL,
                MemorySegment.ofArray(cfg),
            ) as Int
        } catch (_: Throwable) {
            -1
        }
    }

    val isMveH264Available: Boolean
        get() = !forceDisabled && mveSampleY0l2Handle != null && mveEncodeH264Y0l2Handle != null

    val isMveWriteRunsAvailable: Boolean
        get() = !forceDisabled && mveWriteRunsHandle != null

    fun mveWriteRuns(
        src: ByteArray,
        length: Int,
        runPtrs: LongArray,
        runLens: IntArray,
        runCount: Int,
    ): Boolean {
        val h = mveWriteRunsHandle
        if (forceDisabled || h == null || length < 0 || length > src.size || runCount <= 0) return false
        return try {
            (h.invokeExact(
                MemorySegment.ofArray(src),
                length,
                MemorySegment.ofArray(runPtrs),
                MemorySegment.ofArray(runLens),
                runCount,
            ) as Int) == 0
        } catch (_: Throwable) {
            false
        }
    }

    fun mveSampleMacroblocksY0l2(
        pagePtrs: LongArray,
        pageCount: Int,
        vaBaseOff: Int,
        width: Int,
        height: Int,
        stride: Int,
        outY: ByteArray,
        outCb: ByteArray,
        outCr: ByteArray,
        outDetail: ByteArray,
    ): Boolean {
        val h = mveSampleY0l2Handle
        if (forceDisabled || h == null) return false
        return try {
            (h.invokeExact(
                MemorySegment.ofArray(pagePtrs),
                pageCount,
                vaBaseOff,
                width,
                height,
                stride,
                MemorySegment.ofArray(outY),
                MemorySegment.ofArray(outCb),
                MemorySegment.ofArray(outCr),
                MemorySegment.ofArray(outDetail),
            ) as Int) == 0
        } catch (_: Throwable) {
            false
        }
    }

    fun mveEncodeH264SliceY0l2(
        cfg: IntArray,
        mbY: ByteArray?,
        mbCb: ByteArray?,
        mbCr: ByteArray?,
        luma4x4: ByteArray?,
        prevY: ByteArray?,
        prevCb: ByteArray?,
        prevCr: ByteArray?,
        prevDetail: ByteArray?,
        prevEdges: ByteArray?,
        prevChromaEdges: ByteArray?,
        prevPcmOffsets: IntArray?,
        prevPcmSlab: ByteArray?,
        curEdges: ByteArray?,
        curChromaEdges: ByteArray?,
        curPcmOffsets: IntArray?,
        curPcmSlab: ByteArray?,
        outCurPcmUsed: IntArray?,
        y0l2PagePtrs: LongArray?,
        outNal: ByteArray,
    ): Int {
        val h = mveEncodeH264Y0l2Handle
        if (forceDisabled || h == null || cfg.size < 12) return -1
        return try {
            h.invokeExact(
                MemorySegment.ofArray(cfg),
                if (mbY != null) MemorySegment.ofArray(mbY) else MemorySegment.NULL,
                if (mbCb != null) MemorySegment.ofArray(mbCb) else MemorySegment.NULL,
                if (mbCr != null) MemorySegment.ofArray(mbCr) else MemorySegment.NULL,
                if (luma4x4 != null) MemorySegment.ofArray(luma4x4) else MemorySegment.NULL,
                if (prevY != null) MemorySegment.ofArray(prevY) else MemorySegment.NULL,
                if (prevCb != null) MemorySegment.ofArray(prevCb) else MemorySegment.NULL,
                if (prevCr != null) MemorySegment.ofArray(prevCr) else MemorySegment.NULL,
                if (prevDetail != null) MemorySegment.ofArray(prevDetail) else MemorySegment.NULL,
                if (prevEdges != null) MemorySegment.ofArray(prevEdges) else MemorySegment.NULL,
                if (prevChromaEdges != null) MemorySegment.ofArray(prevChromaEdges) else MemorySegment.NULL,
                if (prevPcmOffsets != null) MemorySegment.ofArray(prevPcmOffsets) else MemorySegment.NULL,
                if (prevPcmSlab != null && prevPcmSlab.isNotEmpty()) MemorySegment.ofArray(prevPcmSlab) else MemorySegment.NULL,
                if (curEdges != null && curEdges.isNotEmpty()) MemorySegment.ofArray(curEdges) else MemorySegment.NULL,
                if (curChromaEdges != null && curChromaEdges.isNotEmpty()) MemorySegment.ofArray(curChromaEdges) else MemorySegment.NULL,
                if (curPcmOffsets != null) MemorySegment.ofArray(curPcmOffsets) else MemorySegment.NULL,
                if (curPcmSlab != null && curPcmSlab.isNotEmpty()) MemorySegment.ofArray(curPcmSlab) else MemorySegment.NULL,
                if (outCurPcmUsed != null && outCurPcmUsed.isNotEmpty()) MemorySegment.ofArray(outCurPcmUsed) else MemorySegment.NULL,
                if (y0l2PagePtrs != null) MemorySegment.ofArray(y0l2PagePtrs) else MemorySegment.NULL,
                MemorySegment.ofArray(outNal),
            ) as Int
        } catch (_: Throwable) {
            -1
        }
    }

    val isMvePackDecodedY0l2Available: Boolean
        get() = !forceDisabled && mvePackDecodedY0l2Handle != null

    /**
     * Packs decoded planar YUV420 (8-bit or 10-bit LE) directly into 10-bit packed 2x2 Y0L2 tiles
     * across translated 4 KiB MVE guest RAM pages in a single critical FFM call.
     */
    fun mvePackDecodedY0l2(
        yuv: ByteArray,
        bitDepth: Int,
        width: Int,
        height: Int,
        dstPagePtrs: LongArray,
        dstPageCount: Int,
        dstVaBaseOff: Int,
        dstStride: Int,
    ): Boolean {
        val h = mvePackDecodedY0l2Handle
        if (forceDisabled || h == null) return false
        return try {
            (h.invokeExact(
                MemorySegment.ofArray(yuv),
                bitDepth,
                width,
                height,
                MemorySegment.ofArray(dstPagePtrs),
                dstPageCount,
                dstVaBaseOff,
                dstStride,
            ) as Int) == 0
        } catch (_: Throwable) {
            false
        }
    }

    /**
     * Copies [height] rows of [rowBytes] at [stride] byte pitch from heap [src] into direct native
     * [dst] in a single critical FFM call while preserving dst padding bytes `[rowBytes .. stride)`.
     */
    fun copyStrided2dDirect(
        src: ByteArray,
        dst: MemorySegment,
        rowBytes: Int,
        stride: Int,
        height: Int,
    ): Boolean {
        val h = copyStrided2dHandle
        if (forceDisabled || h == null || !dst.isNative || height <= 0 || rowBytes <= 0 || stride < rowBytes) return false
        val totalSpan = (height - 1).toLong() * stride.toLong() + rowBytes.toLong()
        if (src.size.toLong() < totalSpan || dst.byteSize() < totalSpan) return false
        return try {
            (h.invokeExact(MemorySegment.ofArray(src), dst, rowBytes, stride, height) as Int) == 0
        } catch (_: Throwable) {
            false
        }
    }

    /**
     * Generalized strided 2D copy between arbitrary [MemorySegment]s (native guest RAM or heap)
     * with independent src/dst strides and optional 4:2:2 swizzle (`0`=raw, `1`=YYUV->UYVY, `2`=UYVY->YYUV).
     */
    fun copyStrided2dExDirect(
        src: MemorySegment,
        srcStride: Int,
        dst: MemorySegment,
        dstStride: Int,
        rowBytes: Int,
        height: Int,
        swizzleMode: Int = 0,
    ): Boolean {
        val h = copyStrided2dExHandle
        if (forceDisabled || h == null || height <= 0 || rowBytes <= 0 || srcStride < rowBytes || dstStride < rowBytes) return false
        val srcSpan = (height - 1).toLong() * srcStride.toLong() + rowBytes.toLong()
        val dstSpan = (height - 1).toLong() * dstStride.toLong() + rowBytes.toLong()
        if (src.byteSize() < srcSpan || dst.byteSize() < dstSpan) return false
        return try {
            (h.invokeExact(src, srcStride, dst, dstStride, rowBytes, height, swizzleMode) as Int) == 0
        } catch (_: Throwable) {
            false
        }
    }

    val isPackReccMovieStripAvailable: Boolean
        get() = !forceDisabled && packReccMovieStripHandle != null

    /**
     * Native AVX-512 / AVX2 / SSE2 RECC_S movie strip packer operating directly on heap or off-heap
     * [MemorySegment] source and destination buffers with zero intermediate copy.
     */
    fun packReccMovieStrip(
        src: MemorySegment,
        dst: MemorySegment,
        srcW: Int,
        srcH: Int,
        srcStride: Int,
        srcIsYyuv422: Boolean,
        width: Int,
        frameHeight: Int,
        firstRow: Int,
        rows: Int,
        outputRows: Int,
        dstStride: Int,
        threads: Int = 0,
    ): Boolean {
        val h = packReccMovieStripHandle
        if (forceDisabled || h == null) return false
        return try {
            (
                h.invokeExact(
                    src,
                    dst,
                    srcW,
                    srcH,
                    srcStride,
                    if (srcIsYyuv422) 1 else 0,
                    width,
                    frameHeight,
                    firstRow,
                    rows,
                    outputRows,
                    dstStride,
                    threads,
                ) as Int
                ) == 0
        } catch (_: Throwable) {
            false
        }
    }

    val isBayerAeCdafHistAvailable: Boolean
        get() = !forceDisabled && bayerAeCdafHistHandle != null

    /**
     * Multi-threaded AVX-512 / AVX2 `vpmaddwd` 16x16 Bayer AE grid reduction +
     * optional 4-bank privatized RGGB histogram + optional multi-band CDAF contrast reduction
     * in a single zero-copy critical Panama FFM call.
     */
    fun bayerAeCdafHistMt(
        raw: ByteArray,
        aeCfg: IntArray,
        outCellSumR: LongArray,
        outCellSumG1: LongArray,
        outCellSumG2: LongArray,
        outCellSumB: LongArray,
        outCellCount: IntArray,
        outHistRggb: IntArray? = null,
        afCfg: IntArray? = null,
        afRects: IntArray? = null,
        outAfMaxG: IntArray? = null,
        outAfSumG: LongArray? = null,
        outAfCntG: IntArray? = null,
        outAfEdge: LongArray? = null,
        outAfBands: LongArray? = null,
    ): Boolean {
        val h = bayerAeCdafHistHandle
        if (forceDisabled || h == null || aeCfg.size < 8) return false
        return try {
            (
                h.invokeExact(
                    MemorySegment.ofArray(raw),
                    MemorySegment.ofArray(aeCfg),
                    MemorySegment.ofArray(outCellSumR),
                    MemorySegment.ofArray(outCellSumG1),
                    MemorySegment.ofArray(outCellSumG2),
                    MemorySegment.ofArray(outCellSumB),
                    MemorySegment.ofArray(outCellCount),
                    if (outHistRggb != null) MemorySegment.ofArray(outHistRggb) else MemorySegment.NULL,
                    if (afCfg != null) MemorySegment.ofArray(afCfg) else MemorySegment.NULL,
                    if (afRects != null) MemorySegment.ofArray(afRects) else MemorySegment.NULL,
                    if (outAfMaxG != null) MemorySegment.ofArray(outAfMaxG) else MemorySegment.NULL,
                    if (outAfSumG != null) MemorySegment.ofArray(outAfSumG) else MemorySegment.NULL,
                    if (outAfCntG != null) MemorySegment.ofArray(outAfCntG) else MemorySegment.NULL,
                    if (outAfEdge != null) MemorySegment.ofArray(outAfEdge) else MemorySegment.NULL,
                    if (outAfBands != null) MemorySegment.ofArray(outAfBands) else MemorySegment.NULL,
                ) as Int
                ) == 0
        } catch (_: Throwable) {
            false
        }
    }

    val isMveHevcAvailable: Boolean
        get() = !forceDisabled && mveSampleY0l2Handle != null && mveEncodeHevcY0l2Handle != null

    /**
     * Native C H.265 / HEVC (Main / Main 10 CABAC + PCM + Skip) slice encoder directly over Y0L2 page pointers.
     * 100% bit-exact (0-byte diff) match to `MaliV61BitstreamEncoder.buildH265Picture + HevcIntraSlice`.
     */
    fun mveEncodeHevcSliceY0l2(
        cfg: IntArray,
        mbY: ByteArray?,
        mbCb: ByteArray?,
        mbCr: ByteArray?,
        fineLuma: ByteArray?,
        prevY: ByteArray?,
        prevCb: ByteArray?,
        prevCr: ByteArray?,
        prevFine: ByteArray?,
        prevBorders: ShortArray?,
        prevPcmOffsets: IntArray?,
        prevPcmSlab: ShortArray?,
        curBorders: ShortArray?,
        curPcmOffsets: IntArray?,
        curPcmSlab: ShortArray?,
        outCurPcmUsed: IntArray?,
        y0l2PagePtrs: LongArray?,
        outNal: ByteArray,
    ): Int {
        val h = mveEncodeHevcY0l2Handle
        if (forceDisabled || h == null || cfg.size < 13) return -1
        return try {
            h.invokeExact(
                MemorySegment.ofArray(cfg),
                if (mbY != null) MemorySegment.ofArray(mbY) else MemorySegment.NULL,
                if (mbCb != null) MemorySegment.ofArray(mbCb) else MemorySegment.NULL,
                if (mbCr != null) MemorySegment.ofArray(mbCr) else MemorySegment.NULL,
                if (fineLuma != null) MemorySegment.ofArray(fineLuma) else MemorySegment.NULL,
                if (prevY != null) MemorySegment.ofArray(prevY) else MemorySegment.NULL,
                if (prevCb != null) MemorySegment.ofArray(prevCb) else MemorySegment.NULL,
                if (prevCr != null) MemorySegment.ofArray(prevCr) else MemorySegment.NULL,
                if (prevFine != null) MemorySegment.ofArray(prevFine) else MemorySegment.NULL,
                if (prevBorders != null) MemorySegment.ofArray(prevBorders) else MemorySegment.NULL,
                if (prevPcmOffsets != null) MemorySegment.ofArray(prevPcmOffsets) else MemorySegment.NULL,
                if (prevPcmSlab != null) MemorySegment.ofArray(prevPcmSlab) else MemorySegment.NULL,
                if (curBorders != null) MemorySegment.ofArray(curBorders) else MemorySegment.NULL,
                if (curPcmOffsets != null) MemorySegment.ofArray(curPcmOffsets) else MemorySegment.NULL,
                if (curPcmSlab != null) MemorySegment.ofArray(curPcmSlab) else MemorySegment.NULL,
                if (outCurPcmUsed != null) MemorySegment.ofArray(outCurPcmUsed) else MemorySegment.NULL,
                if (y0l2PagePtrs != null) MemorySegment.ofArray(y0l2PagePtrs) else MemorySegment.NULL,
                MemorySegment.ofArray(outNal),
            ) as Int
        } catch (_: Throwable) {
            -1
        }
    }

    val isStillUpscaleAvailable: Boolean
        get() = !forceDisabled && upscaleBayerStripHandle != null && upscaleYyuv422StripHandle != null

    /**
     * Multi-threaded AVX-512 / AVX2 102MP still Bayer strip upscaler directly into guest RAM
     * with non-temporal streaming stores (zero staging copy, zero L3 eviction).
     */
    fun upscaleBayerStripMt(
        src: ByteArray,
        srcW: Int,
        srcH: Int,
        is16Bit: Boolean,
        cropX: Int,
        cropY: Int,
        cropW: Int,
        cropH: Int,
        dst: MemorySegment,
        dstW: Int,
        frameH: Int,
        firstRow: Int,
        rows: Int,
        dstStride: Int,
        dstBits: Int,
        threads: Int = 0,
    ): Boolean {
        val h = upscaleBayerStripHandle
        if (forceDisabled || h == null) return false
        return try {
            (
                h.invokeExact(
                    MemorySegment.ofArray(src),
                    srcW,
                    srcH,
                    if (is16Bit) 1 else 0,
                    cropX,
                    cropY,
                    cropW,
                    cropH,
                    dst,
                    dstW,
                    frameH,
                    firstRow,
                    rows,
                    dstStride,
                    dstBits,
                    threads,
                ) as Int
                ) == 0
        } catch (_: Throwable) {
            false
        }
    }

    /**
     * Multi-threaded AVX-512 / AVX2 102MP still UYVY422/YYUV422 strip upscaler directly into
     * guest RAM with non-temporal streaming stores (zero staging copy, zero L3 eviction).
     */
    fun upscaleYyuv422StripMt(
        src: ByteArray,
        srcW: Int,
        srcH: Int,
        srcStride: Int,
        cropOffX: Int,
        cropOffY: Int,
        cropW: Int,
        cropH: Int,
        dst: MemorySegment,
        dstW: Int,
        dstH: Int,
        dstStride: Int,
        firstRow: Int,
        frameH: Int,
        threads: Int = 0,
    ): Boolean {
        val h = upscaleYyuv422StripHandle
        if (forceDisabled || h == null) return false
        return try {
            (
                h.invokeExact(
                    MemorySegment.ofArray(src),
                    srcW,
                    srcH,
                    srcStride,
                    cropOffX,
                    cropOffY,
                    cropW,
                    cropH,
                    dst,
                    dstW,
                    dstH,
                    dstStride,
                    firstRow,
                    frameH,
                    threads,
                ) as Int
                ) == 0
        } catch (_: Throwable) {
            false
        }
    }

    /** Returns `true` if runtime SSE4.1 SIMD tier is enabled in `libfuji_isp_simd`. */
    fun hasSse41(): Boolean {
        val h = hasSse41Handle ?: return false
        return try {
            (h.invokeExact() as Int) != 0
        } catch (_: Throwable) {
            false
        }
    }

    /**
     * Multi-threaded AVX2 / SSE4.1 / Scalar RETCH bilinear resampler operating directly on
     * guest RAM (tiled Y0L2 or linear YYUV422 -> linear YYUV422), 0-LSB bit-exact.
     */
    fun retchResampleMt(
        src: MemorySegment,
        dst: MemorySegment,
        tiled: Boolean,
        srcW: Int,
        srcH: Int,
        srcStride: Int,
        dstW: Int,
        dstH: Int,
        dstStride: Int,
        originX: Long,
        originY: Long,
        stepX: Long,
        stepY: Long,
        threads: Int = 0,
    ): Boolean {
        val h = retchResampleHandle
        if (forceDisabled || h == null) return false
        return try {
            (
                h.invokeExact(
                    src,
                    dst,
                    if (tiled) 1 else 0,
                    srcW,
                    srcH,
                    srcStride,
                    dstW,
                    dstH,
                    dstStride,
                    originX,
                    originY,
                    stepX,
                    stepY,
                    threads,
                ) as Int
                ) == 0
        } catch (_: Throwable) {
            false
        }
    }
}
