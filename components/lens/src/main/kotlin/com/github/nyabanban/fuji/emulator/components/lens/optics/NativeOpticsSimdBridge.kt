package com.github.nyabanban.fuji.emulator.components.lens.optics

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
 * Zero-copy Panama FFM bridge in `:components:lens` to `libfuji_isp_simd.so` / `fuji_isp_simd.dll`
 * for Wave 3 CPU optical pipeline kernels:
 * - `fuji_optics_depth_bokeh_f32_mt` (AVX-512 / AVX2+FMA / SSE4.1 / Scalar depth-aware disk bokeh)
 * - `fuji_optics_warp_f32_mt` (MT IBIS/Brown-Conrady/CA/vignetting optical warp)
 * - `fuji_optics_mosaic_readout_mt` (AVX2 / SSE4.1 / Scalar noiseless & bit-exact SplitMix64 noisy CFA readout)
 */
object NativeOpticsSimdBridge {
    private val log = Logger.getLogger(NativeOpticsSimdBridge::class.java.name)
    const val ABI_VERSION = 1

    const val WARP_FLAG_HAS_DISTORTION = 1 shl 0
    const val WARP_FLAG_HAS_LATERAL_CA = 1 shl 1
    const val WARP_FLAG_HAS_VIGNETTING = 1 shl 2
    const val WARP_FLAG_USE_BICUBIC = 1 shl 3
    const val WARP_FLAG_CLAMP_BORDER = 1 shl 4

    private val libraryArena = Arena.global()
    private val depthBokehHandle: MethodHandle?
    private val sparsePupilBokehHandle: MethodHandle?
    private val shapedBokehHandle: MethodHandle?
    private val warpHandle: MethodHandle?
    private val mosaicReadoutHandle: MethodHandle?
    private val hasSse41Handle: MethodHandle?

    val loadedLibraryPath: String?
    val backendName: String

    @Volatile
    internal var forceDisabled: Boolean = false

    val isAvailable: Boolean
        get() = !forceDisabled && depthBokehHandle != null && warpHandle != null && mosaicReadoutHandle != null

    val isSparsePupilBokehAvailable: Boolean
        get() = !forceDisabled && sparsePupilBokehHandle != null

    val isShapedBokehAvailable: Boolean
        get() = !forceDisabled && shapedBokehHandle != null

    init {
        val disabledByEnv = System.getenv("FUJI_ISP_SIMD")?.equals("0", ignoreCase = true) == true ||
            System.getenv("FUJI_ISP_SIMD")?.equals("false", ignoreCase = true) == true
        val disabledByProp = System.getProperty("fuji.isp.simd")?.equals("false", ignoreCase = true) == true

        var resolvedPath: String? = null
        var resolvedBackend = "kotlin-fallback"
        var hBokeh: MethodHandle? = null
        var hSparseBokeh: MethodHandle? = null
        var hShapedBokeh: MethodHandle? = null
        var hWarp: MethodHandle? = null
        var hMosaic: MethodHandle? = null
        var hSse41: MethodHandle? = null

        if (!disabledByEnv && !disabledByProp) {
            val candidate = discoverLibraryPath()
            if (candidate != null) {
                try {
                    val lib = SymbolLookup.libraryLookup(candidate, libraryArena)
                    val linker = Linker.nativeLinker()
                    val critical = Linker.Option.critical(true)
                    val hAbi = linker.downcallHandle(
                        lib.find("fuji_isp_simd_abi_version").orElseThrow(),
                        FunctionDescriptor.of(ValueLayout.JAVA_INT),
                    )
                    if ((hAbi.invokeExact() as Int) == ABI_VERSION) {
                        val hBackend = linker.downcallHandle(
                            lib.find("fuji_isp_simd_backend_name").orElseThrow(),
                            FunctionDescriptor.of(ValueLayout.ADDRESS),
                        )
                        hSse41 = lib.find("fuji_isp_simd_has_sse41").orElse(null)?.let { sym ->
                            linker.downcallHandle(sym, FunctionDescriptor.of(ValueLayout.JAVA_INT))
                        }
                        hBokeh = lib.find("fuji_optics_depth_bokeh_f32_mt").orElse(null)?.let { sym ->
                            linker.downcallHandle(
                                sym,
                                FunctionDescriptor.of(
                                    ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.JAVA_INT, ValueLayout.JAVA_INT, ValueLayout.JAVA_INT, ValueLayout.JAVA_FLOAT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.JAVA_INT,
                                ),
                                critical,
                            )
                        }
                        hSparseBokeh = lib.find("fuji_optics_sparse_pupil_bokeh_f32_mt").orElse(null)?.let { sym ->
                            linker.downcallHandle(
                                sym,
                                FunctionDescriptor.of(
                                    ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.JAVA_INT, ValueLayout.JAVA_INT,
                                    ValueLayout.JAVA_FLOAT, ValueLayout.JAVA_FLOAT, ValueLayout.JAVA_FLOAT, ValueLayout.JAVA_FLOAT,
                                    ValueLayout.JAVA_FLOAT, ValueLayout.JAVA_FLOAT, ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.JAVA_INT,
                                ),
                                critical,
                            )
                        }
                        hShapedBokeh = lib.find("fuji_optics_shaped_bokeh_f32_mt").orElse(null)?.let { sym ->
                            linker.downcallHandle(
                                sym,
                                FunctionDescriptor.of(
                                    ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.ADDRESS, ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.JAVA_INT,
                                    ValueLayout.JAVA_INT, ValueLayout.JAVA_INT,
                                    ValueLayout.JAVA_FLOAT, ValueLayout.JAVA_FLOAT, ValueLayout.JAVA_FLOAT, ValueLayout.JAVA_FLOAT,
                                    ValueLayout.JAVA_FLOAT, ValueLayout.JAVA_FLOAT, ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.JAVA_INT,
                                ),
                                critical,
                            )
                        }
                        hWarp = lib.find("fuji_optics_warp_f32_mt").orElse(null)?.let { sym ->
                            linker.downcallHandle(
                                sym,
                                FunctionDescriptor.of(
                                    ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.JAVA_INT, ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.JAVA_INT, ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.JAVA_INT, ValueLayout.JAVA_INT,
                                ),
                                critical,
                            )
                        }
                        hMosaic = lib.find("fuji_optics_mosaic_readout_mt").orElse(null)?.let { sym ->
                            linker.downcallHandle(
                                sym,
                                FunctionDescriptor.of(
                                    ValueLayout.JAVA_INT,
                                    ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                                    ValueLayout.JAVA_INT, ValueLayout.JAVA_INT, ValueLayout.JAVA_INT, ValueLayout.JAVA_INT,
                                    ValueLayout.JAVA_INT, ValueLayout.JAVA_INT, ValueLayout.JAVA_LONG,
                                    ValueLayout.JAVA_DOUBLE, ValueLayout.JAVA_DOUBLE, ValueLayout.JAVA_DOUBLE,
                                    ValueLayout.JAVA_DOUBLE, ValueLayout.JAVA_DOUBLE, ValueLayout.JAVA_INT,
                                ),
                                critical,
                            )
                        }
                        val namePtr = hBackend.invokeExact() as MemorySegment
                        resolvedBackend = if (namePtr != MemorySegment.NULL) {
                            namePtr.reinterpret(64L).getString(0L)
                        } else {
                            "native-isp-simd"
                        }
                        resolvedPath = candidate.toAbsolutePath().toString()
                    }
                } catch (t: Throwable) {
                    log.warning("[FALLBACK][lens-optics-simd] Failed to load native SIMD library ($candidate): ${t.javaClass.simpleName}: ${t.message}")
                }
            }
        }
        loadedLibraryPath = resolvedPath
        backendName = resolvedBackend
        depthBokehHandle = hBokeh
        sparsePupilBokehHandle = hSparseBokeh
        shapedBokehHandle = hShapedBokeh
        warpHandle = hWarp
        mosaicReadoutHandle = hMosaic
        hasSse41Handle = hSse41
    }

    private fun discoverLibraryPath(): Path? {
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
        var dir: File? = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(5) {
            if (dir != null) {
                candidates.add(File(dir, "runtime/native/$libName"))
                candidates.add(File(dir, ".tools/isp-simd/$buildSubdir/$libName"))
                candidates.add(File(dir, ".tools/isp-simd/$libName"))
                dir = dir.parentFile
            }
        }
        candidates.add(File("/opt/fuji-cache/isp-simd/$buildSubdir/$libName"))
        candidates.add(File("/opt/fuji-cache/isp-simd/$libName"))
        return candidates.firstOrNull { it.isFile }?.toPath()
    }

    fun hasSse41(): Boolean {
        val h = hasSse41Handle ?: return false
        return try { (h.invokeExact() as Int) != 0 } catch (_: Throwable) { false }
    }

    fun depthBokehF32Mt(
        inR: FloatArray,
        inG: FloatArray?,
        inB: FloatArray?,
        depth: FloatArray,
        cocMap: FloatArray,
        distLut: FloatArray,
        distLutRadius: Int,
        width: Int,
        height: Int,
        minBokehRadius: Float,
        outR: FloatArray,
        outG: FloatArray?,
        outB: FloatArray?,
        threads: Int = 0,
    ): Boolean {
        val h = depthBokehHandle
        if (forceDisabled || h == null) return false
        return try {
            val rc = h.invokeExact(
                MemorySegment.ofArray(inR),
                if (inG != null) MemorySegment.ofArray(inG) else MemorySegment.NULL,
                if (inB != null) MemorySegment.ofArray(inB) else MemorySegment.NULL,
                MemorySegment.ofArray(depth),
                MemorySegment.ofArray(cocMap),
                MemorySegment.ofArray(distLut),
                distLutRadius, width, height, minBokehRadius,
                MemorySegment.ofArray(outR),
                if (outG != null) MemorySegment.ofArray(outG) else MemorySegment.NULL,
                if (outB != null) MemorySegment.ofArray(outB) else MemorySegment.NULL,
                threads,
            ) as Int
            rc == 0
        } catch (_: Throwable) {
            false
        }
    }

    fun sparsePupilBokehF32Mt(
        inR: FloatArray,
        inG: FloatArray?,
        inB: FloatArray?,
        depth: FloatArray,
        cocMap: FloatArray,
        binStarts: IntArray,
        binCounts: IntArray,
        binRads: IntArray,
        numBins: Int,
        tapOff: IntArray,
        tapDx: IntArray,
        tapDy: IntArray,
        tapDist: FloatArray,
        tapW: FloatArray,
        width: Int,
        height: Int,
        scaleR: Float,
        scaleG: Float,
        scaleB: Float,
        maxR: Float,
        minBokehRadius: Float,
        catsEyeEff: Float,
        isLoca: Boolean,
        outR: FloatArray,
        outG: FloatArray?,
        outB: FloatArray?,
        threads: Int = 0,
    ): Boolean {
        val h = sparsePupilBokehHandle
        if (forceDisabled || h == null) return false
        return try {
            val rc = h.invokeExact(
                MemorySegment.ofArray(inR),
                if (inG != null) MemorySegment.ofArray(inG) else MemorySegment.NULL,
                if (inB != null) MemorySegment.ofArray(inB) else MemorySegment.NULL,
                MemorySegment.ofArray(depth),
                MemorySegment.ofArray(cocMap),
                MemorySegment.ofArray(binStarts),
                MemorySegment.ofArray(binCounts),
                MemorySegment.ofArray(binRads),
                numBins,
                MemorySegment.ofArray(tapOff),
                MemorySegment.ofArray(tapDx),
                MemorySegment.ofArray(tapDy),
                MemorySegment.ofArray(tapDist),
                MemorySegment.ofArray(tapW),
                width, height,
                scaleR, scaleG, scaleB, maxR,
                minBokehRadius, catsEyeEff,
                if (isLoca) 1 else 0,
                MemorySegment.ofArray(outR),
                if (outG != null) MemorySegment.ofArray(outG) else MemorySegment.NULL,
                if (outB != null) MemorySegment.ofArray(outB) else MemorySegment.NULL,
                threads,
            ) as Int
            rc == 0
        } catch (_: Throwable) {
            false
        }
    }

    fun shapedBokehF32Mt(
        inR: FloatArray,
        inG: FloatArray,
        inB: FloatArray,
        depth: FloatArray,
        cocBase: FloatArray,
        distLut: FloatArray,
        distLutRadius: Int,
        polyScaleLut: FloatArray?,
        radialLut: FloatArray?,
        radialModSteps: Int,
        width: Int,
        height: Int,
        scaleR: Float,
        scaleG: Float,
        scaleB: Float,
        maxR: Float,
        minBokehRadius: Float,
        catsEyeEff: Float,
        isLoca: Boolean,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
        threads: Int = 0,
    ): Boolean {
        val h = shapedBokehHandle
        if (forceDisabled || h == null) return false
        return try {
            val rc = h.invokeExact(
                MemorySegment.ofArray(inR),
                MemorySegment.ofArray(inG),
                MemorySegment.ofArray(inB),
                MemorySegment.ofArray(depth),
                MemorySegment.ofArray(cocBase),
                MemorySegment.ofArray(distLut),
                distLutRadius,
                if (polyScaleLut != null) MemorySegment.ofArray(polyScaleLut) else MemorySegment.NULL,
                if (radialLut != null) MemorySegment.ofArray(radialLut) else MemorySegment.NULL,
                radialModSteps,
                width, height,
                scaleR, scaleG, scaleB, maxR,
                minBokehRadius, catsEyeEff,
                if (isLoca) 1 else 0,
                MemorySegment.ofArray(outR),
                MemorySegment.ofArray(outG),
                MemorySegment.ofArray(outB),
                threads,
            ) as Int
            rc == 0
        } catch (_: Throwable) {
            false
        }
    }

    fun warpF32Mt(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        srcDepth: FloatArray?,
        srcW: Int,
        srcH: Int,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
        outDepth: FloatArray?,
        dstW: Int,
        dstH: Int,
        params: DoubleArray,
        flags: Int,
        threads: Int = 0,
    ): Boolean {
        val h = warpHandle
        if (forceDisabled || h == null) return false
        return try {
            val rc = h.invokeExact(
                MemorySegment.ofArray(srcR),
                MemorySegment.ofArray(srcG),
                MemorySegment.ofArray(srcB),
                if (srcDepth != null) MemorySegment.ofArray(srcDepth) else MemorySegment.NULL,
                srcW, srcH,
                MemorySegment.ofArray(outR),
                MemorySegment.ofArray(outG),
                MemorySegment.ofArray(outB),
                if (outDepth != null) MemorySegment.ofArray(outDepth) else MemorySegment.NULL,
                dstW, dstH,
                MemorySegment.ofArray(params),
                flags,
                threads,
            ) as Int
            rc == 0
        } catch (_: Throwable) {
            false
        }
    }

    fun mosaicReadoutMt(
        red: FloatArray,
        green: FloatArray,
        blue: FloatArray,
        dst: MemorySegment,
        width: Int,
        height: Int,
        bayerPattern: Int,
        bytesPerSample: Int,
        maxCode: Int,
        enableNoise: Boolean,
        seedFrameKey: Long,
        radToElectrons: Double,
        fullWell: Double,
        electronToAdu: Double,
        readNoiseAduScale: Double,
        blackLevel: Double,
        threads: Int = 0,
    ): Boolean {
        val h = mosaicReadoutHandle
        if (forceDisabled || h == null) return false
        return try {
            val rc = h.invokeExact(
                MemorySegment.ofArray(red),
                MemorySegment.ofArray(green),
                MemorySegment.ofArray(blue),
                dst,
                width, height, bayerPattern, bytesPerSample, maxCode,
                if (enableNoise) 1 else 0,
                seedFrameKey,
                radToElectrons, fullWell, electronToAdu, readNoiseAduScale, blackLevel,
                threads,
            ) as Int
            rc == 0
        } catch (_: Throwable) {
            false
        }
    }
}
