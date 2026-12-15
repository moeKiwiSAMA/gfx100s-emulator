package com.github.nyabanban.fuji.emulator.components.lens.optics

import com.github.nyabanban.fuji.emulator.api.Exposure
import com.github.nyabanban.fuji.emulator.api.LensOpticalHook
import com.github.nyabanban.fuji.emulator.api.OpticalPupilMask
import com.github.nyabanban.fuji.emulator.api.SensorGeometry
import java.nio.ByteBuffer
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.ceil
import kotlin.math.cos
import kotlin.math.exp
import kotlin.math.floor
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin
import kotlin.math.sqrt

/**
 * Flat planar linear-radiance RGB image backed by primitive [FloatArray] buffers.
 *
 * Planar storage enables zero-allocation per-channel sub-pixel resampling during lateral
 * chromatic aberration and depth-aware bokeh convolution.
 */
class LinearRgbImage(
    val width: Int,
    val height: Int,
    val red: FloatArray,
    val green: FloatArray,
    val blue: FloatArray,
) {
    init {
        require(width >= 1 && height >= 1) { "Image dimensions must be positive: ${width}x$height" }
        val expected = Math.multiplyExact(width, height)
        require(red.size == expected && green.size == expected && blue.size == expected) {
            "Channel arrays must each have size $expected (got R=${red.size}, G=${green.size}, B=${blue.size})"
        }
    }

    /** Pixel count (`width * height`). */
    val pixelCount: Int get() = width * height

    companion object {
        /** Allocates a blank (`0.0f`) linear RGB image of size [width] x [height]. */
        fun allocate(width: Int, height: Int): LinearRgbImage {
            val size = Math.multiplyExact(width, height)
            return LinearRgbImage(width, height, FloatArray(size), FloatArray(size), FloatArray(size))
        }

        /** Creates a uniform linear RGB image filled with `([r], [g], [b])`. */
        fun uniform(width: Int, height: Int, r: Float, g: Float, b: Float): LinearRgbImage {
            val size = Math.multiplyExact(width, height)
            return LinearRgbImage(
                width = width,
                height = height,
                red = FloatArray(size) { r },
                green = FloatArray(size) { g },
                blue = FloatArray(size) { b },
            )
        }

        /** Converts an interleaved `[R0, G0, B0, ...]` [FloatArray] into planar [LinearRgbImage]. */
        fun fromInterleavedRgb(width: Int, height: Int, interleaved: FloatArray): LinearRgbImage {
            val size = Math.multiplyExact(width, height)
            require(interleaved.size == Math.multiplyExact(size, 3)) {
                "Expected ${size * 3} interleaved floats, got ${interleaved.size}"
            }
            val r = FloatArray(size)
            val g = FloatArray(size)
            val b = FloatArray(size)
            var src = 0
            for (i in 0 until size) {
                r[i] = interleaved[src++]
                g[i] = interleaved[src++]
                b[i] = interleaved[src++]
            }
            return LinearRgbImage(width, height, r, g, b)
        }
    }
}

/**
 * Reusable scratch buffers for [CpuOpticalPipeline] so repeated frame renders incur zero heap
 * allocations once warmed up for a given sensor resolution.
 */
class OpticalFrameWorkspace(initialPixels: Int = 0) {
    internal var opticalR: FloatArray = FloatArray(initialPixels)
    internal var opticalG: FloatArray = FloatArray(initialPixels)
    internal var opticalB: FloatArray = FloatArray(initialPixels)
    internal var bokehR: FloatArray = FloatArray(initialPixels)
    internal var bokehG: FloatArray = FloatArray(initialPixels)
    internal var bokehB: FloatArray = FloatArray(initialPixels)
    internal var warpedDepth: FloatArray = FloatArray(initialPixels)
    internal var cocMap: FloatArray = FloatArray(initialPixels)
    internal var planarTmp: FloatArray = FloatArray(initialPixels)
    internal var blurColSum: DoubleArray = DoubleArray(0)
    internal var polyScaleLut: FloatArray = FloatArray(0)
    internal var pupilMaskLut: FloatArray = FloatArray(0)
    internal var pupilMaskRowMinLx: IntArray = IntArray(0)
    internal var pupilMaskRowMaxLx: IntArray = IntArray(0)
    internal var pupilMaskLutKey: Long = 0L
    internal var sparsePupilKey: Long = 0L
    internal var sparsePupilWidth: Int = 0
    internal var sparsePupilMaxR: Int = 0
    internal var sparsePupilRimBits: Long = 0L
    internal var sparsePupilOnionBits: Long = 0L
    internal var sparsePupilBins: Array<SparsePupilKernel?> = emptyArray()
    internal var flatBinStarts: IntArray = IntArray(0)
    internal var flatBinCounts: IntArray = IntArray(0)
    internal var flatBinRads: IntArray = IntArray(0)
    internal var flatTapOff: IntArray = IntArray(0)
    internal var flatTapDx: IntArray = IntArray(0)
    internal var flatTapDy: IntArray = IntArray(0)
    internal var flatTapDist: FloatArray = FloatArray(0)
    internal var flatTapW: FloatArray = FloatArray(0)
    internal var outputBayerBuffer: ByteArray = ByteArray(0)

    internal class SparsePupilKernel(
        val radInt: Int,
        val count: Int,
        val dx: IntArray,
        val dy: IntArray,
        val off: IntArray,
        val dist: FloatArray,
        val weight: FloatArray,
    )

    internal fun ensureOpticalCapacity(pixelCount: Int) {
        if (opticalR.size < pixelCount) {
            opticalR = FloatArray(pixelCount)
            opticalG = FloatArray(pixelCount)
            opticalB = FloatArray(pixelCount)
        }
    }

    internal fun ensureBokehCapacity(pixelCount: Int) {
        if (bokehR.size < pixelCount) {
            bokehR = FloatArray(pixelCount)
            bokehG = FloatArray(pixelCount)
            bokehB = FloatArray(pixelCount)
            warpedDepth = FloatArray(pixelCount)
            cocMap = FloatArray(pixelCount)
            planarTmp = FloatArray(pixelCount)
        }
    }

    internal fun ensureBlurColSum(width: Int): DoubleArray {
        if (blurColSum.size < width) {
            blurColSum = DoubleArray(width)
        }
        return blurColSum
    }

    internal fun ensurePolyScaleLut(size: Int): FloatArray {
        if (polyScaleLut.size < size) {
            polyScaleLut = FloatArray(size)
        }
        return polyScaleLut
    }

    internal fun ensurePupilMaskLut(mask: OpticalPupilMask, radius: Int): FloatArray {
        val stride = radius * 2 + 1
        val size = stride * stride
        if (pupilMaskLut.size == size && pupilMaskRowMinLx.size == stride && pupilMaskLutKey == mask.cacheKey) {
            return pupilMaskLut
        }
        val lut = if (pupilMaskLut.size == size) pupilMaskLut else FloatArray(size).also { pupilMaskLut = it }
        val minLx = if (pupilMaskRowMinLx.size == stride) pupilMaskRowMinLx else IntArray(stride).also { pupilMaskRowMinLx = it }
        val maxLx = if (pupilMaskRowMaxLx.size == stride) pupilMaskRowMaxLx else IntArray(stride).also { pupilMaskRowMaxLx = it }
        val invR = 1.0 / radius.toDouble()
        var idx = 0
        for (ly in 0 until stride) {
            val uy = (ly - radius) * invR
            var rowMin = stride
            var rowMax = -1
            for (lx in 0 until stride) {
                val ux = (lx - radius) * invR
                val w = mask.pupilWeight(ux, uy).toFloat().coerceIn(0f, 1f)
                lut[idx++] = w
                if (w > 0f) {
                    if (lx < rowMin) rowMin = lx
                    rowMax = lx
                }
            }
            minLx[ly] = rowMin
            maxLx[ly] = rowMax
        }
        pupilMaskLutKey = mask.cacheKey
        return lut
    }

    internal fun ensureSparsePupilKernels(
        mask: OpticalPupilMask,
        lut: FloatArray,
        lutRadius: Int,
        width: Int,
        maxRadiusPx: Int,
        radialLut: FloatArray?,
        radialModSteps: Int,
        rimHighlight: Double,
        onionRing: Double,
    ): Array<SparsePupilKernel?> {
        val rimBits = rimHighlight.toBits()
        val onionBits = onionRing.toBits()
        val maxBin = (maxRadiusPx * 4).coerceAtLeast(1)
        if (sparsePupilBins.size == maxBin + 1 &&
            sparsePupilKey == mask.cacheKey &&
            sparsePupilWidth == width &&
            sparsePupilMaxR == maxRadiusPx &&
            sparsePupilRimBits == rimBits &&
            sparsePupilOnionBits == onionBits
        ) {
            return sparsePupilBins
        }
        val lutStride = lutRadius * 2 + 1
        val bins = arrayOfNulls<SparsePupilKernel>(maxBin + 1)
        val tmpDx = IntArray((maxRadiusPx * 2 + 3) * (maxRadiusPx * 2 + 3))
        val tmpDy = IntArray(tmpDx.size)
        val tmpOff = IntArray(tmpDx.size)
        val tmpDist = FloatArray(tmpDx.size)
        val tmpW = FloatArray(tmpDx.size)
        for (bin in 1..maxBin) {
            val r = bin * 0.25f
            val radInt = ceil(r.toDouble()).toInt()
            val outerLimitSq = (r + 0.5f) * (r + 0.5f)
            val invR = lutRadius.toFloat() / r
            val invRadScale = radialModSteps.toFloat() / r
            var count = 0
            for (dy in -radInt..radInt) {
                val ly = (lutRadius + 0.5f - dy * invR).toInt()
                if (ly !in 0 until lutStride) continue
                val dySq = (dy * dy).toFloat()
                if (dySq > outerLimitSq) continue
                val pRow = ly * lutStride
                val yOff = dy * width
                for (dx in -radInt..radInt) {
                    val dSq = dx * dx + dySq
                    if (dSq > outerLimitSq) continue
                    val lx = (lutRadius + 0.5f - dx * invR).toInt()
                    if (lx !in 0 until lutStride) continue
                    var w = lut[pRow + lx]
                    if (w <= 0f) continue
                    val dist = sqrt(dSq)
                    if (radialLut != null) {
                        val uIdx = (dist * invRadScale + 0.5f).toInt().coerceIn(0, radialModSteps)
                        w *= radialLut[uIdx]
                    }
                    tmpDx[count] = dx
                    tmpDy[count] = dy
                    tmpOff[count] = yOff + dx
                    tmpDist[count] = dist
                    tmpW[count] = w
                    count++
                }
            }
            bins[bin] = SparsePupilKernel(
                radInt = radInt,
                count = count,
                dx = tmpDx.copyOf(count),
                dy = tmpDy.copyOf(count),
                off = tmpOff.copyOf(count),
                dist = tmpDist.copyOf(count),
                weight = tmpW.copyOf(count),
            )
        }
        sparsePupilKey = mask.cacheKey
        sparsePupilWidth = width
        sparsePupilMaxR = maxRadiusPx
        sparsePupilRimBits = rimBits
        sparsePupilOnionBits = onionBits
        sparsePupilBins = bins
        val numBins = maxBin + 1
        val bStarts = IntArray(numBins)
        val bCounts = IntArray(numBins)
        val bRads = IntArray(numBins)
        var totalTaps = 0
        for (bin in 1..maxBin) {
            val k = bins[bin]
            if (k != null) {
                bStarts[bin] = totalTaps
                bCounts[bin] = k.count
                bRads[bin] = k.radInt
                totalTaps += k.count
            }
        }
        val safeTotal = totalTaps.coerceAtLeast(1)
        val fOff = IntArray(safeTotal)
        val fDx = IntArray(safeTotal)
        val fDy = IntArray(safeTotal)
        val fDist = FloatArray(safeTotal)
        val fW = FloatArray(safeTotal)
        for (bin in 1..maxBin) {
            val k = bins[bin] ?: continue
            val st = bStarts[bin]
            val cnt = k.count
            if (cnt > 0) {
                System.arraycopy(k.off, 0, fOff, st, cnt)
                System.arraycopy(k.dx, 0, fDx, st, cnt)
                System.arraycopy(k.dy, 0, fDy, st, cnt)
                System.arraycopy(k.dist, 0, fDist, st, cnt)
                System.arraycopy(k.weight, 0, fW, st, cnt)
            }
        }
        flatBinStarts = bStarts
        flatBinCounts = bCounts
        flatBinRads = bRads
        flatTapOff = fOff
        flatTapDx = fDx
        flatTapDy = fDy
        flatTapDist = fDist
        flatTapW = fW
        return bins
    }

    internal fun ensureOutputBayer(byteCount: Int): ByteArray {
        if (outputBayerBuffer.size < byteCount) {
            outputBayerBuffer = ByteArray(byteCount)
        }
        return outputBayerBuffer
    }
}

/**
 * Pure-Kotlin deterministic CPU optical + CMOS sensor reference engine (`M-Optics P2`).
 *
 * Serves as both the headless-CI / no-Vulkan production fallback and the bit-exact reference
 * oracle against which future `libfuji-optics-vk` Vulkan Compute shaders are verified.
 *
 * Pipeline stages:
 * 1. **IBIS 5-axis sensor pose** (`shiftX`, `shiftY`, `roll`, optional `pitch`/`yaw`).
 * 2. **Brown-Conrady lens distortion** (`k1`, `k2`, `p1`, `p2`), **zoom / focus-breathing scale**,
 *    and **lateral R/G/B chromatic aberration** (`caRedScale`, `caBlueScale`) with sub-pixel
 *    [SamplingMode.BILINEAR] or [SamplingMode.BICUBIC] interpolation.
 * 3. **Optical vignetting** (`cos^p(theta)` + mechanical corner falloff).
 * 4. **Optional depth-buffer Circle-of-Confusion (CoC) bokeh** driven by thin-lens `fNumber`,
 *    `focusDistanceM`, `sensorWidthMm`, and optional `longitudinalCaDefocusMm`.
 * 5. **CMOS Bayer CFA mosaicking & physical noise** via [CmosNoiseModel] into a packed
 *    little-endian Bayer [ByteBuffer] matching `component-api` [SensorGeometry] and [Exposure].
 *
 * **Allocation discipline**: Inner pixel loops operate strictly on flat primitive arrays
 * (`FloatArray`) and scalar primitives with zero per-pixel object allocations, striped across
 * [OpticalParallelExecutor] when [parallelThreads] > 1.
 *
 * @property maxBokehRadiusPx Hard cap on the CoC gather disk radius in pixels (`>= 0`).
 * @property parallelThreads Maximum worker stripes for parallelizable optical passes (`>= 1`).
 */
class CpuOpticalPipeline(
    val maxBokehRadiusPx: Int = DEFAULT_MAX_BOKEH_RADIUS_PX,
    val parallelThreads: Int = OpticalParallelExecutor.defaultThreadCount,
) {
    init {
        require(maxBokehRadiusPx >= 0) { "maxBokehRadiusPx must be non-negative, got $maxBokehRadiusPx" }
        require(parallelThreads >= 1) { "parallelThreads must be positive, got $parallelThreads" }
    }

    private fun effectiveThreads(pixelCount: Int): Int =
        if (parallelThreads > 1 && pixelCount >= PARALLEL_PIXEL_THRESHOLD) parallelThreads else 1

    private fun nativeThreads(pixelCount: Int): Int =
        if (parallelThreads > 1 && pixelCount >= PARALLEL_PIXEL_THRESHOLD) 0 else 1

    /**
     * Renders [source] through the optical model ([profile], [ibis], optional [depthMeters]) and
     * CMOS physical sensor readout ([geometry], [exposure], [noiseConfig]) into [destination],
     * returning the number of bytes written.
     */
    fun render(
        source: LinearRgbImage,
        geometry: SensorGeometry,
        exposure: Exposure,
        profile: OpticalLensProfile = OpticalLensProfile.fromLensParameters(exposure.lens),
        ibis: IbisShiftState = IbisShiftState.ZERO,
        noiseConfig: CmosNoiseConfig = CmosNoiseConfig(),
        destination: ByteBuffer,
        depthMeters: FloatArray? = null,
        planarSubjectDistanceM: Double? = null,
        samplingMode: SamplingMode = SamplingMode.BILINEAR,
        borderMode: BorderMode = BorderMode.BLACK,
        frameIndex: Long = 0L,
        workspace: OpticalFrameWorkspace = OpticalFrameWorkspace(),
        filterTransmittance: Double = 1.0,
        pupilMask: OpticalPupilMask? = null,
        lensHook: LensOpticalHook? = null,
    ): Int {
        CmosNoiseModel.validateGeometryAndExposure(geometry, exposure, noiseConfig)
        if (depthMeters != null) {
            require(depthMeters.size == source.pixelCount) {
                "depthMeters length (${depthMeters.size}) must match source pixelCount (${source.pixelCount})"
            }
        }

        val (finalR, finalG, finalB) = renderOpticalLinearRgb(
            source = source,
            dstWidth = geometry.width,
            dstHeight = geometry.height,
            profile = profile,
            ibis = ibis,
            depthMeters = depthMeters,
            planarSubjectDistanceM = planarSubjectDistanceM,
            samplingMode = samplingMode,
            borderMode = borderMode,
            workspace = workspace,
            pupilMask = pupilMask,
            lensHook = lensHook,
        )

        val effTrans = (profile.transmission * filterTransmittance.coerceIn(0.0, 1.0)).coerceIn(0.0, 1.0)
        return CmosNoiseModel.mosaicAndReadout(
            red = finalR,
            green = finalG,
            blue = finalB,
            geometry = geometry,
            exposure = exposure,
            config = noiseConfig,
            destination = destination,
            fNumber = profile.fNumber,
            transmission = effTrans,
            frameIndex = frameIndex,
            parallelThreads = parallelThreads,
        )
    }

    /**
     * Executes only the pre-Bayer optical stages into [workspace] and returns direct references to
     * the workspace's `(finalR, finalG, finalB)` planes with zero array copies.
     *
     * Used by [LensOpticalSceneFilter]'s Stage-1 optical cache so AE exposure/ISO updates only
     * re-run [CmosNoiseModel.mosaicAndReadout] (~1 ms) instead of repeating warp + CoC bokeh.
     */
    internal fun renderOpticalLinearRgb(
        source: LinearRgbImage,
        dstWidth: Int,
        dstHeight: Int,
        profile: OpticalLensProfile = OpticalLensProfile.IDENTITY,
        ibis: IbisShiftState = IbisShiftState.ZERO,
        depthMeters: FloatArray? = null,
        planarSubjectDistanceM: Double? = null,
        samplingMode: SamplingMode = SamplingMode.BILINEAR,
        borderMode: BorderMode = BorderMode.BLACK,
        workspace: OpticalFrameWorkspace = OpticalFrameWorkspace(),
        pupilMask: OpticalPupilMask? = null,
        lensHook: LensOpticalHook? = null,
    ): Triple<FloatArray, FloatArray, FloatArray> {
        require(dstWidth >= 1 && dstHeight >= 1) {
            "Destination dimensions must be positive: ${dstWidth}x$dstHeight"
        }
        if (depthMeters != null) {
            require(depthMeters.size == source.pixelCount) {
                "depthMeters length (${depthMeters.size}) must match source pixelCount (${source.pixelCount})"
            }
        }
        val dstPixels = Math.multiplyExact(dstWidth, dstHeight)
        workspace.ensureOpticalCapacity(dstPixels)
        val planarCocRadiusPx = if (depthMeters == null && planarSubjectDistanceM != null && maxBokehRadiusPx > 0) {
            profile.circleOfConfusionRadiusPixels(planarSubjectDistanceM, dstWidth).coerceAtMost(maxBokehRadiusPx.toDouble())
        } else {
            0.0
        }
        val usePlanarBlur = planarCocRadiusPx > MIN_BOKEH_RADIUS_PX
        // A flat source at a known distance still images a point through the selected pupil.
        val useDepthBokeh = maxBokehRadiusPx > 0 && (depthMeters != null ||
            (planarSubjectDistanceM != null && lensHook != null) || (usePlanarBlur && pupilMask?.active == true))
        val useContrastDrop = profile.effectiveContrastDrop() > MIN_EFFECT_EPSILON
        if (useDepthBokeh || usePlanarBlur || useContrastDrop) {
            workspace.ensureBokehCapacity(dstPixels)
        }

        runOpticalWarpPass(
            source = source,
            depthMeters = depthMeters,
            dstW = dstWidth,
            dstH = dstHeight,
            profile = profile,
            ibis = ibis,
            samplingMode = samplingMode,
            borderMode = borderMode,
            outR = workspace.opticalR,
            outG = workspace.opticalG,
            outB = workspace.opticalB,
            outDepth = if (depthMeters != null && useDepthBokeh) workspace.warpedDepth else null,
            lensHook = lensHook,
        )
        if (depthMeters == null && useDepthBokeh && planarSubjectDistanceM != null) {
            workspace.warpedDepth.fill(planarSubjectDistanceM.toFloat(), 0, dstPixels)
        }

        return runPostWarpOpticalStages(
            dstW = dstWidth,
            dstH = dstHeight,
            profile = profile,
            useDepthBokeh = useDepthBokeh,
            usePlanarBlur = usePlanarBlur,
            planarCocRadiusPx = planarCocRadiusPx,
            workspace = workspace,
            pupilMask = pupilMask,
            lensHook = lensHook,
        )
    }

    /**
     * Executes only the pre-Bayer optical stages (IBIS, Brown-Conrady distortion, zoom, lateral CA,
     * vignetting, image-circle cutoff, optional depth-buffer or planar CoC defocus with shaped bokeh
     * & LoCA, wide-open spherical contrast drop, and highlight flare/ghosting) and returns a fresh
     * planar [LinearRgbImage].
     */
    fun renderLinearRgb(
        source: LinearRgbImage,
        dstWidth: Int,
        dstHeight: Int,
        profile: OpticalLensProfile = OpticalLensProfile.IDENTITY,
        ibis: IbisShiftState = IbisShiftState.ZERO,
        depthMeters: FloatArray? = null,
        planarSubjectDistanceM: Double? = null,
        samplingMode: SamplingMode = SamplingMode.BILINEAR,
        borderMode: BorderMode = BorderMode.BLACK,
        workspace: OpticalFrameWorkspace = OpticalFrameWorkspace(),
        pupilMask: OpticalPupilMask? = null,
        lensHook: LensOpticalHook? = null,
    ): LinearRgbImage {
        val dstPixels = Math.multiplyExact(dstWidth, dstHeight)
        val (srcR, srcG, srcB) = renderOpticalLinearRgb(
            source = source,
            dstWidth = dstWidth,
            dstHeight = dstHeight,
            profile = profile,
            ibis = ibis,
            depthMeters = depthMeters,
            planarSubjectDistanceM = planarSubjectDistanceM,
            samplingMode = samplingMode,
            borderMode = borderMode,
            workspace = workspace,
            pupilMask = pupilMask,
            lensHook = lensHook,
        )

        return LinearRgbImage(
            width = dstWidth,
            height = dstHeight,
            red = srcR.copyOf(dstPixels),
            green = srcG.copyOf(dstPixels),
            blue = srcB.copyOf(dstPixels),
        )
    }

    private fun runPostWarpOpticalStages(
        dstW: Int,
        dstH: Int,
        profile: OpticalLensProfile,
        useDepthBokeh: Boolean,
        usePlanarBlur: Boolean,
        planarCocRadiusPx: Double,
        workspace: OpticalFrameWorkspace,
        pupilMask: OpticalPupilMask? = null,
        lensHook: LensOpticalHook? = null,
    ): Triple<FloatArray, FloatArray, FloatArray> {
        var curR: FloatArray
        var curG: FloatArray
        var curB: FloatArray
        if (useDepthBokeh) {
            runDepthBokehPass(
                inR = workspace.opticalR,
                inG = workspace.opticalG,
                inB = workspace.opticalB,
                depth = workspace.warpedDepth,
                width = dstW,
                height = dstH,
                profile = profile,
                cocMap = workspace.cocMap,
                outR = workspace.bokehR,
                outG = workspace.bokehG,
                outB = workspace.bokehB,
                workspace = workspace,
                pupilMask = pupilMask,
                lensHook = lensHook,
            )
            curR = workspace.bokehR
            curG = workspace.bokehG
            curB = workspace.bokehB
        } else if (usePlanarBlur) {
            runPlanarDefocusPass(
                inR = workspace.opticalR,
                inG = workspace.opticalG,
                inB = workspace.opticalB,
                width = dstW,
                height = dstH,
                cocRadiusPx = planarCocRadiusPx,
                tmp = workspace.planarTmp,
                colSum = workspace.ensureBlurColSum(dstW),
                outR = workspace.bokehR,
                outG = workspace.bokehG,
                outB = workspace.bokehB,
            )
            curR = workspace.bokehR
            curG = workspace.bokehG
            curB = workspace.bokehB
        } else {
            curR = workspace.opticalR
            curG = workspace.opticalG
            curB = workspace.opticalB
        }

        val contrastDrop = profile.effectiveContrastDrop()
        val ranContrastDrop = contrastDrop > MIN_EFFECT_EPSILON
        if (ranContrastDrop) {
            val outR = if (curR === workspace.opticalR) workspace.bokehR else workspace.opticalR
            val outG = if (curG === workspace.opticalG) workspace.bokehG else workspace.opticalG
            val outB = if (curB === workspace.opticalB) workspace.bokehB else workspace.opticalB
            applyWideOpenContrastDropPass(
                inR = curR,
                inG = curG,
                inB = curB,
                width = dstW,
                height = dstH,
                contrastDrop = contrastDrop,
                tmp = workspace.planarTmp,
                colSum = workspace.ensureBlurColSum(dstW),
                outR = outR,
                outG = outG,
                outB = outB,
            )
            curR = outR
            curG = outG
            curB = outB
        }

        val ranFlare = profile.flareStrength > MIN_EFFECT_EPSILON && applyLensFlarePass(
            r = curR,
            g = curG,
            b = curB,
            width = dstW,
            height = dstH,
            profile = profile,
        )

        // Rear mount baffle / physical image circle strictly blocks stray glow or flare outside imageCircleMm.
        if ((ranContrastDrop || ranFlare) && profile.hasImageCircleFalloff(dstW, dstH)) {
            applyImageCircleBaffleCutoff(curR, curG, curB, dstW, dstH, profile)
        }

        return Triple(curR, curG, curB)
    }

    private fun runOpticalWarpPass(
        source: LinearRgbImage,
        depthMeters: FloatArray?,
        dstW: Int,
        dstH: Int,
        profile: OpticalLensProfile,
        ibis: IbisShiftState,
        samplingMode: SamplingMode,
        borderMode: BorderMode,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
        outDepth: FloatArray?,
        lensHook: LensOpticalHook? = null,
    ) {
        val srcW = source.width
        val srcH = source.height
        val srcR = source.red
        val srcG = source.green
        val srcB = source.blue

        val dstCx = (dstW - 1) * 0.5
        val dstCy = (dstH - 1) * 0.5
        val srcCx = (srcW - 1) * 0.5
        val srcCy = (srcH - 1) * 0.5
        val dstHalfDiag = max(hypot(dstCx, dstCy), 1.0)
        val invDstHalfDiag = 1.0 / dstHalfDiag

        val aspectScale = if (dstW == srcW && dstH == srcH) {
            1.0
        } else {
            val sx = if (dstCx > 0.0) srcCx / dstCx else 1.0
            val sy = if (dstCy > 0.0) srcCy / dstCy else 1.0
            min(sx, sy)
        }
        val normToSrcPx = aspectScale * dstHalfDiag

        val effFocalMm = profile.effectiveFocalLengthMm()
        val focalLengthPx = (effFocalMm / profile.sensorWidthMm) * dstW.toDouble()
        val shiftX = ibis.effectiveShiftXPixels(focalLengthPx)
        val shiftY = ibis.effectiveShiftYPixels(focalLengthPx)
        val cosRoll = cos(ibis.rollRadians)
        val sinRoll = sin(ibis.rollRadians)

        val k1 = profile.k1
        val k2 = profile.k2
        val p1 = profile.p1
        val p2 = profile.p2
        val hasDistortion = k1 != 0.0 || k2 != 0.0 || p1 != 0.0 || p2 != 0.0
        val invZoom = 1.0 / profile.zoomScale()
        val invCaRed = 1.0 / profile.caRedScale
        val invCaBlue = 1.0 / profile.caBlueScale
        val hasLateralCa = profile.caRedScale != 1.0 || profile.caBlueScale != 1.0
        val hasVignetting = profile.cos4Power > 0.0 ||
            profile.mechanicalVignetting > 0.0 ||
            profile.hasImageCircleFalloff(dstW, dstH)
        val useBicubic = samplingMode == SamplingMode.BICUBIC
        val clampBorder = borderMode == BorderMode.CLAMP

        // Precompute vignetting invariants once per frame instead of per pixel.
        val mmPerPx = profile.sensorWidthMm / dstW.toDouble()
        val icRadiusMm = profile.imageCircleMm * 0.5
        val onsetMm = icRadiusMm * OpticalLensProfile.IMAGE_CIRCLE_ONSET_RATIO
        val invTransitionMm = 1.0 / (icRadiusMm - onsetMm)
        val effFSq = effFocalMm * effFocalMm
        val invHalfDiagSq = 1.0 / (dstHalfDiag * dstHalfDiag)
        val srcMaxX = (srcW - 1).toDouble()
        val srcMaxY = (srcH - 1).toDouble()
        val srcMaxXInt = srcW - 1
        val srcMaxYInt = srcH - 1
        val zoomNormToSrcPx = invZoom * normToSrcPx

        if (lensHook == null && NativeOpticsSimdBridge.isAvailable) {
            var warpFlags = 0
            if (hasDistortion) warpFlags = warpFlags or NativeOpticsSimdBridge.WARP_FLAG_HAS_DISTORTION
            if (hasLateralCa) warpFlags = warpFlags or NativeOpticsSimdBridge.WARP_FLAG_HAS_LATERAL_CA
            if (hasVignetting) warpFlags = warpFlags or NativeOpticsSimdBridge.WARP_FLAG_HAS_VIGNETTING
            if (useBicubic) warpFlags = warpFlags or NativeOpticsSimdBridge.WARP_FLAG_USE_BICUBIC
            if (clampBorder) warpFlags = warpFlags or NativeOpticsSimdBridge.WARP_FLAG_CLAMP_BORDER
            val params = doubleArrayOf(
                dstCx, dstCy, srcCx, srcCy,
                invDstHalfDiag, normToSrcPx, zoomNormToSrcPx, invZoom,
                shiftX, shiftY, cosRoll, sinRoll,
                k1, k2, p1, p2,
                invCaRed, invCaBlue,
                mmPerPx, icRadiusMm, onsetMm, invTransitionMm,
                effFSq, invHalfDiagSq, profile.cos4Power, profile.mechanicalVignetting,
            )
            if (NativeOpticsSimdBridge.warpF32Mt(
                    srcR = srcR, srcG = srcG, srcB = srcB, srcDepth = depthMeters,
                    srcW = srcW, srcH = srcH,
                    outR = outR, outG = outG, outB = outB, outDepth = outDepth,
                    dstW = dstW, dstH = dstH,
                    params = params, flags = warpFlags,
                    threads = nativeThreads(dstW * dstH),
                )
            ) {
                return
            }
        }

        OpticalParallelExecutor.parallelStripes(
            totalWork = dstH,
            threads = effectiveThreads(dstW * dstH),
            minChunkSize = 16,
        ) { yStart, yEnd ->
            val hookUv = if (lensHook != null) DoubleArray(2) else null
            var dstIdx = yStart * dstW
            for (y in yStart until yEnd) {
                val dyShift = (y.toDouble() - dstCy) - shiftY
                val dySinRoll = dyShift * sinRoll
                val dyCosRoll = dyShift * cosRoll
                for (x in 0 until dstW) {
                    val dxShift = (x.toDouble() - dstCx) - shiftX

                    // Inverse IBIS roll around optical center.
                    val px = dxShift * cosRoll + dySinRoll
                    val py = -dxShift * sinRoll + dyCosRoll

                    val nx = px * invDstHalfDiag
                    val ny = py * invDstHalfDiag

                    var ux = nx
                    var uy = ny
                    var insideImageCircle = true
                    if (lensHook != null && hookUv != null && lensHook.warpUv(nx, ny, effFocalMm, profile.focusDistanceM, profile.fNumber, hookUv)) {
                        ux = hookUv[0]
                        uy = hookUv[1]
                        if (!ux.isFinite() || !uy.isFinite()) {
                            insideImageCircle = false
                        }
                    } else if (hasDistortion) {
                        val r2 = nx * nx + ny * ny
                        val radialFactor = 1.0 + k1 * r2 + k2 * r2 * r2
                        if (radialFactor <= MIN_RADIAL_FACTOR) {
                            insideImageCircle = false
                        } else {
                            val invRadial = 1.0 / radialFactor
                            val tangX = 2.0 * p1 * nx * ny + p2 * (r2 + 2.0 * nx * nx)
                            val tangY = p1 * (r2 + 2.0 * ny * ny) + 2.0 * p2 * nx * ny
                            ux = nx * invRadial - tangX
                            uy = ny * invRadial - tangY
                        }
                    }

                    if (!insideImageCircle) {
                        outR[dstIdx] = 0f
                        outG[dstIdx] = 0f
                        outB[dstIdx] = 0f
                        if (outDepth != null) outDepth[dstIdx] = 0f
                        dstIdx++
                        continue
                    }

                    val sxG = srcCx + ux * zoomNormToSrcPx
                    val syG = srcCy + uy * zoomNormToSrcPx

                    val rVal: Double
                    val gVal: Double
                    val bVal: Double
                    if (!hasLateralCa && !useBicubic) {
                        if (!clampBorder && (sxG < -EDGE_EPSILON || sxG > srcMaxX + EDGE_EPSILON || syG < -EDGE_EPSILON || syG > srcMaxY + EDGE_EPSILON)) {
                            rVal = 0.0
                            gVal = 0.0
                            bVal = 0.0
                        } else {
                            val cx = sxG.coerceIn(0.0, srcMaxX)
                            val cy = syG.coerceIn(0.0, srcMaxY)
                            val x0 = floor(cx).toInt().coerceIn(0, srcMaxXInt)
                            val y0 = floor(cy).toInt().coerceIn(0, srcMaxYInt)
                            val x1 = if (x0 < srcMaxXInt) x0 + 1 else srcMaxXInt
                            val y1 = if (y0 < srcMaxYInt) y0 + 1 else srcMaxYInt
                            val fx = cx - x0
                            val fy = cy - y0
                            val row0 = y0 * srcW
                            val row1 = y1 * srcW
                            val i00 = row0 + x0
                            val i10 = row0 + x1
                            val i01 = row1 + x0
                            val i11 = row1 + x1

                            val rTop = srcR[i00].toDouble() + (srcR[i10].toDouble() - srcR[i00].toDouble()) * fx
                            val rBot = srcR[i01].toDouble() + (srcR[i11].toDouble() - srcR[i01].toDouble()) * fx
                            rVal = rTop + (rBot - rTop) * fy

                            val gTop = srcG[i00].toDouble() + (srcG[i10].toDouble() - srcG[i00].toDouble()) * fx
                            val gBot = srcG[i01].toDouble() + (srcG[i11].toDouble() - srcG[i01].toDouble()) * fx
                            gVal = gTop + (gBot - gTop) * fy

                            val bTop = srcB[i00].toDouble() + (srcB[i10].toDouble() - srcB[i00].toDouble()) * fx
                            val bBot = srcB[i01].toDouble() + (srcB[i11].toDouble() - srcB[i01].toDouble()) * fx
                            bVal = bTop + (bBot - bTop) * fy
                        }
                    } else if (hasLateralCa) {
                        val zx = ux * invZoom
                        val zy = uy * invZoom
                        gVal = samplePlane(srcG, srcW, srcH, sxG, syG, useBicubic, clampBorder)
                        val sxR = srcCx + (zx * invCaRed) * normToSrcPx
                        val syR = srcCy + (zy * invCaRed) * normToSrcPx
                        val sxB = srcCx + (zx * invCaBlue) * normToSrcPx
                        val syB = srcCy + (zy * invCaBlue) * normToSrcPx
                        rVal = samplePlane(srcR, srcW, srcH, sxR, syR, useBicubic, clampBorder)
                        bVal = samplePlane(srcB, srcW, srcH, sxB, syB, useBicubic, clampBorder)
                    } else {
                        gVal = samplePlane(srcG, srcW, srcH, sxG, syG, true, clampBorder)
                        rVal = samplePlane(srcR, srcW, srcH, sxG, syG, true, clampBorder)
                        bVal = samplePlane(srcB, srcW, srcH, sxG, syG, true, clampBorder)
                    }

                    val vig = if (hasVignetting) {
                        profile.vignettingGainPrecomputed(
                            dxPx = px,
                            dyPx = py,
                            mmPerPx = mmPerPx,
                            icRadiusMm = icRadiusMm,
                            onsetMm = onsetMm,
                            invTransitionMm = invTransitionMm,
                            effFSq = effFSq,
                            invHalfDiagSq = invHalfDiagSq,
                        )
                    } else {
                        1.0
                    }
                    outR[dstIdx] = (rVal * vig).toFloat()
                    outG[dstIdx] = (gVal * vig).toFloat()
                    outB[dstIdx] = (bVal * vig).toFloat()

                    if (outDepth != null && depthMeters != null) {
                        outDepth[dstIdx] = sampleDepthNearest(depthMeters, srcW, srcH, sxG, syG, clampBorder)
                    }
                    dstIdx++
                }
            }
        }
    }

    private fun runPlanarDefocusPass(
        inR: FloatArray,
        inG: FloatArray,
        inB: FloatArray,
        width: Int,
        height: Int,
        cocRadiusPx: Double,
        tmp: FloatArray,
        colSum: DoubleArray,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
    ) {
        val radius = (cocRadiusPx * 0.65).roundToInt().coerceIn(1, max(1, maxBokehRadiusPx))
        val blend = ((cocRadiusPx - MIN_BOKEH_RADIUS_PX) / 0.75).coerceIn(0.0, 1.0).toFloat()
        val passes = if (cocRadiusPx >= 1.25) 2 else 1
        blurPlaneSeparable(inR, tmp, colSum, outR, width, height, radius, passes, blend)
        blurPlaneSeparable(inG, tmp, colSum, outG, width, height, radius, passes, blend)
        blurPlaneSeparable(inB, tmp, colSum, outB, width, height, radius, passes, blend)
    }

    private fun blurPlaneSeparable(
        input: FloatArray,
        tmp: FloatArray,
        colSum: DoubleArray,
        output: FloatArray,
        width: Int,
        height: Int,
        radius: Int,
        passes: Int,
        blend: Float,
    ) {
        boxBlurHorizontal(input, tmp, width, height, radius)
        boxBlurVertical(tmp, output, colSum, width, height, radius)
        for (p in 1 until passes) {
            boxBlurHorizontal(output, tmp, width, height, radius)
            boxBlurVertical(tmp, output, colSum, width, height, radius)
        }
        if (blend < 1.0f) {
            val count = width * height
            for (i in 0 until count) {
                val orig = input[i]
                output[i] = orig + (output[i] - orig) * blend
            }
        }
    }

    private fun boxBlurHorizontal(
        src: FloatArray,
        dst: FloatArray,
        width: Int,
        height: Int,
        radius: Int,
    ) {
        val invWin = 1.0 / (2 * radius + 1)
        val maxX = width - 1
        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = effectiveThreads(width * height),
            minChunkSize = 16,
        ) { yStart, yEnd ->
            for (y in yStart until yEnd) {
                val row = y * width
                var sum = src[row].toDouble() * (radius + 1)
                for (k in 1..radius) {
                    sum += src[row + min(k, maxX)].toDouble()
                }
                dst[row] = (sum * invWin).toFloat()
                for (x in 1 until width) {
                    val addIdx = row + min(x + radius, maxX)
                    val subIdx = row + max(x - radius - 1, 0)
                    sum += src[addIdx].toDouble() - src[subIdx].toDouble()
                    dst[row + x] = (sum * invWin).toFloat()
                }
            }
        }
    }

    private fun boxBlurVertical(
        src: FloatArray,
        dst: FloatArray,
        colSum: DoubleArray,
        width: Int,
        height: Int,
        radius: Int,
    ) {
        val invWin = 1.0 / (2 * radius + 1)
        val maxY = height - 1
        val initScale = (radius + 1).toDouble()
        OpticalParallelExecutor.parallelStripes(
            totalWork = width,
            threads = effectiveThreads(width * height),
            minChunkSize = 32,
        ) { xStart, xEnd ->
            for (x in xStart until xEnd) {
                colSum[x] = src[x].toDouble() * initScale
            }
            for (k in 1..radius) {
                val kRow = min(k, maxY) * width
                for (x in xStart until xEnd) {
                    colSum[x] += src[kRow + x].toDouble()
                }
            }
            for (x in xStart until xEnd) {
                dst[x] = (colSum[x] * invWin).toFloat()
            }
            for (y in 1 until height) {
                val addRow = min(y + radius, maxY) * width
                val subRow = max(y - radius - 1, 0) * width
                val dstRow = y * width
                for (x in xStart until xEnd) {
                    val s = colSum[x] + (src[addRow + x].toDouble() - src[subRow + x].toDouble())
                    colSum[x] = s
                    dst[dstRow + x] = (s * invWin).toFloat()
                }
            }
        }
    }

    private fun applyWideOpenContrastDropPass(
        inR: FloatArray,
        inG: FloatArray,
        inB: FloatArray,
        width: Int,
        height: Int,
        contrastDrop: Double,
        tmp: FloatArray,
        colSum: DoubleArray,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
    ) {
        val count = width * height
        if (count <= 0) return
        val radius = (min(width, height) * 0.025).roundToInt().coerceIn(1, 5)
        val glowMix = (contrastDrop * 0.55).coerceIn(0.0, 0.45).toFloat()
        val keepMix = 1.0f - glowMix
        var lumSum = 0.0
        val stride = max(1, count / 1024)
        var samples = 0
        var i = 0
        while (i < count) {
            lumSum += 0.2126 * inR[i] + 0.7152 * inG[i] + 0.0722 * inB[i]
            samples++
            i += stride
        }
        val meanLum = if (samples > 0) (lumSum / samples).toFloat() else 0f
        val veilLift = (contrastDrop * 0.06 * meanLum).toFloat()

        fun blendChannel(src: FloatArray, dst: FloatArray) {
            boxBlurHorizontal(src, tmp, width, height, radius)
            boxBlurVertical(tmp, dst, colSum, width, height, radius)
            for (idx in 0 until count) {
                val v = src[idx] * keepMix + dst[idx] * glowMix + veilLift
                dst[idx] = if (v > 0f) v else 0f
            }
        }
        blendChannel(inR, outR)
        blendChannel(inG, outG)
        blendChannel(inB, outB)
    }

    private fun applyImageCircleBaffleCutoff(
        r: FloatArray,
        g: FloatArray,
        b: FloatArray,
        width: Int,
        height: Int,
        profile: OpticalLensProfile,
    ) {
        val cx = (width - 1) * 0.5
        val cy = (height - 1) * 0.5
        val mmPerPx = profile.sensorWidthMm / width.toDouble()
        val icRadiusMm = profile.imageCircleMm * 0.5
        val onsetMm = icRadiusMm * 0.90
        val invTransitionMm = 1.0 / (icRadiusMm - onsetMm).coerceAtLeast(1e-6)
        val onsetSqMm = onsetMm * onsetMm
        val icRadiusSqMm = icRadiusMm * icRadiusMm

        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = effectiveThreads(width * height),
            minChunkSize = 16,
        ) { yStart, yEnd ->
            var idx = yStart * width
            for (py in yStart until yEnd) {
                val dyMm = (py - cy) * mmPerPx
                val dySqMm = dyMm * dyMm
                for (px in 0 until width) {
                    val dxMm = (px - cx) * mmPerPx
                    val rSqMm = dxMm * dxMm + dySqMm
                    if (rSqMm >= icRadiusSqMm) {
                        r[idx] = 0f
                        g[idx] = 0f
                        b[idx] = 0f
                    } else if (rSqMm > onsetSqMm) {
                        val t = ((sqrt(rSqMm) - onsetMm) * invTransitionMm).coerceIn(0.0, 1.0)
                        val mask = (1.0 - t * t * (3.0 - 2.0 * t)).toFloat()
                        r[idx] *= mask
                        g[idx] *= mask
                        b[idx] *= mask
                    }
                    idx++
                }
            }
        }
    }

    private fun applyLensFlarePass(
        r: FloatArray,
        g: FloatArray,
        b: FloatArray,
        width: Int,
        height: Int,
        profile: OpticalLensProfile,
    ): Boolean {
        val strength = profile.flareStrength
        if (strength <= MIN_EFFECT_EPSILON) return false
        val count = width * height
        if (count <= 0) return false

        // Fast highlight scan: skip completely unless peak radiance exceeds threshold.
        var peakLum = 0.0f
        var sumW = 0.0
        var sumX = 0.0
        var sumY = 0.0
        var hotCount = 0
        val step = if (count > 16384) 2 else 1
        var y = 0
        while (y < height) {
            val row = y * width
            var x = 0
            while (x < width) {
                val idx = row + x
                val lum = 0.2126f * r[idx] + 0.7152f * g[idx] + 0.0722f * b[idx]
                if (lum > peakLum) peakLum = lum
                if (lum > FLARE_HIGHLIGHT_THRESHOLD) {
                    val excess = (lum - FLARE_HIGHLIGHT_THRESHOLD).toDouble()
                    sumW += excess
                    sumX += x * excess
                    sumY += y * excess
                    hotCount++
                }
                x += step
            }
            y += step
        }
        if (peakLum <= FLARE_HIGHLIGHT_THRESHOLD || sumW <= 1e-6) return false

        val hx = sumX / sumW
        val hy = sumY / sumW
        val cx = (width - 1) * 0.5
        val cy = (height - 1) * 0.5
        val halfDiag = max(hypot(cx, cy), 1.0)
        // Energy scale bounded smoothly so both small specular suns and bright lamps produce realistic flare.
        val avgExcess = (sumW / max(1, hotCount)).coerceIn(0.05, 4.0)
        val areaScale = sqrt((hotCount.toDouble() * step * step) / (count.toDouble() * 0.015)).coerceIn(0.25, 1.5)
        val flareGain = strength * avgExcess * areaScale

        // Two opposite-axis internal reflection ghosts + wide veiling haze around highlight source.
        val g1x = cx - 0.65 * (hx - cx)
        val g1y = cy - 0.65 * (hy - cy)
        val g1Rad = max(3.0, halfDiag * 0.085)
        val invTwoG1Sq = 1.0 / (2.0 * g1Rad * g1Rad)

        val g2x = cx - 1.25 * (hx - cx)
        val g2y = cy - 1.25 * (hy - cy)
        val g2Rad = max(2.0, halfDiag * 0.050)
        val invTwoG2Sq = 1.0 / (2.0 * g2Rad * g2Rad)

        val veilRad = max(6.0, halfDiag * 0.45)
        val invTwoVeilSq = 1.0 / (2.0 * veilRad * veilRad)

        val tR = (profile.flareTintR * flareGain).toFloat()
        val tG = (profile.flareTintG * flareGain).toFloat()
        val tB = (profile.flareTintB * flareGain).toFloat()

        val g1CutoffSq = g1Rad * g1Rad * 9.0
        val g2CutoffSq = g2Rad * g2Rad * 9.0
        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = effectiveThreads(count),
            minChunkSize = 16,
        ) { yStart, yEnd ->
            var dstIdx = yStart * width
            for (py in yStart until yEnd) {
                val dyH = py - hy
                val dyHSq = dyH * dyH
                val dy1 = py - g1y
                val dy1Sq = dy1 * dy1
                val dy2 = py - g2y
                val dy2Sq = dy2 * dy2
                for (px in 0 until width) {
                    val dxH = px - hx
                    val veil = 0.22 * exp(-(dxH * dxH + dyHSq) * invTwoVeilSq)
                    val dx1 = px - g1x
                    val d1Sq = dx1 * dx1 + dy1Sq
                    val ghost1 = if (d1Sq < g1CutoffSq) 0.34 * exp(-d1Sq * invTwoG1Sq) else 0.0
                    val dx2 = px - g2x
                    val d2Sq = dx2 * dx2 + dy2Sq
                    val ghost2 = if (d2Sq < g2CutoffSq) 0.22 * exp(-d2Sq * invTwoG2Sq) else 0.0
                    val total = (veil + ghost1 + ghost2).toFloat()
                    if (total > 1e-6f) {
                        r[dstIdx] += total * tR
                        g[dstIdx] += total * tG
                        b[dstIdx] += total * tB
                    }
                    dstIdx++
                }
            }
        }
        return true
    }

    private fun runDepthBokehPass(
        inR: FloatArray,
        inG: FloatArray,
        inB: FloatArray,
        depth: FloatArray,
        width: Int,
        height: Int,
        profile: OpticalLensProfile,
        cocMap: FloatArray,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
        workspace: OpticalFrameWorkspace,
        pupilMask: OpticalPupilMask? = null,
        lensHook: LensOpticalHook? = null,
    ) {
        val pixelCount = width * height
        val baseF = profile.effectiveFocalLengthMm()
        val maxR = maxBokehRadiusPx.toFloat()
        val effLoCa = profile.effectiveLongitudinalCaDefocusMm()
        val hasLoCa = abs(effLoCa) > 0.01
        val activeMask = pupilMask?.takeIf { it.active }
        val shaped = profile.hasShapedBokeh() || activeMask != null || lensHook != null
        val polyScaleLut = if (shaped && activeMask == null) buildPolyScaleLutIfNeeded(profile, workspace) else null
        val pupilMaskLut = activeMask?.let { workspace.ensurePupilMaskLut(it, PUPIL_LUT_RADIUS) }
        val pupilRowMinLx = if (pupilMaskLut != null) workspace.pupilMaskRowMinLx else null
        val pupilRowMaxLx = if (pupilMaskLut != null) workspace.pupilMaskRowMaxLx else null
        val sparsePupilBins = if (activeMask != null && pupilMaskLut != null && lensHook == null && maxBokehRadiusPx <= DIST_LUT_RADIUS) {
            val radialLut = buildRadialBokehModLut(profile.bokehRimHighlight, profile.bokehOnionRing)
            workspace.ensureSparsePupilKernels(
                mask = activeMask,
                lut = pupilMaskLut,
                lutRadius = PUPIL_LUT_RADIUS,
                width = width,
                maxRadiusPx = maxBokehRadiusPx,
                radialLut = radialLut,
                radialModSteps = RADIAL_MOD_LUT_STEPS,
                rimHighlight = profile.bokehRimHighlight,
                onionRing = profile.bokehOnionRing,
            )
        } else {
            null
        }

        if (!hasLoCa) {
            computeCocMap(depth, pixelCount, width, height, profile, baseF, maxR, cocMap, lensHook)
            if (sparsePupilBins != null) {
                if (NativeOpticsSimdBridge.isSparsePupilBokehAvailable &&
                    NativeOpticsSimdBridge.sparsePupilBokehF32Mt(
                        inR = inR, inG = inG, inB = inB,
                        depth = depth, cocMap = cocMap,
                        binStarts = workspace.flatBinStarts,
                        binCounts = workspace.flatBinCounts,
                        binRads = workspace.flatBinRads,
                        numBins = workspace.flatBinStarts.size,
                        tapOff = workspace.flatTapOff,
                        tapDx = workspace.flatTapDx,
                        tapDy = workspace.flatTapDy,
                        tapDist = workspace.flatTapDist,
                        tapW = workspace.flatTapW,
                        width = width, height = height,
                        scaleR = 1f, scaleG = 1f, scaleB = 1f, maxR = maxR,
                        minBokehRadius = MIN_BOKEH_RADIUS_PX,
                        catsEyeEff = profile.effectiveCatsEyeStrength().toFloat(),
                        isLoca = false,
                        outR = outR, outG = outG, outB = outB,
                        threads = nativeThreads(pixelCount),
                    )
                ) {
                    return
                }
                applySparsePupilAllChannels(
                    inR = inR,
                    inG = inG,
                    inB = inB,
                    depth = depth,
                    cocMap = cocMap,
                    width = width,
                    height = height,
                    profile = profile,
                    sparseBins = sparsePupilBins,
                    outR = outR,
                    outG = outG,
                    outB = outB,
                )
            } else if (shaped) {
                applyShapedDepthBokehAllChannels(
                    inR = inR,
                    inG = inG,
                    inB = inB,
                    depth = depth,
                    cocMap = cocMap,
                    width = width,
                    height = height,
                    profile = profile,
                    polyScaleLut = polyScaleLut,
                    pupilMaskLut = pupilMaskLut,
                    pupilRowMinLx = pupilRowMinLx,
                    pupilRowMaxLx = pupilRowMaxLx,
                    outR = outR,
                    outG = outG,
                    outB = outB,
                    lensHook = lensHook,
                )
            } else {
                applyDepthAwareDiskBlurAllChannels(
                    inR = inR,
                    inG = inG,
                    inB = inB,
                    depth = depth,
                    cocMap = cocMap,
                    width = width,
                    height = height,
                    outR = outR,
                    outG = outG,
                    outB = outB,
                )
            }
            return
        }

        val fR = (baseF + effLoCa).coerceAtLeast(1e-3)
        val fG = baseF
        val fB = (baseF - effLoCa).coerceAtLeast(1e-3)

        if (sparsePupilBins != null) {
            if (NativeOpticsSimdBridge.isSparsePupilBokehAvailable) {
                val s1 = profile.focusDistanceM
                val pxPerMmRadius = (width.toDouble() / profile.sensorWidthMm) * 0.5
                fun scaleFor(focalMm: Double): Float {
                    val fM = focalMm.coerceAtLeast(1e-3) * 0.001
                    val denom = (s1 - fM).coerceAtLeast(1e-6)
                    return (((fM * fM / profile.fNumber) * 1000.0 / denom) * pxPerMmRadius).toFloat()
                }
                val scaleRf = scaleFor(fR)
                val scaleGf = scaleFor(fG)
                val scaleBf = scaleFor(fB)
                val threads = effectiveThreads(pixelCount)
                OpticalParallelExecutor.parallelStripes(
                    totalWork = pixelCount,
                    threads = threads,
                    minChunkSize = 4096,
                ) { start, end ->
                    for (i in start until end) {
                        val d = depth[i].toDouble()
                        cocMap[i] = when {
                            d > 0.0 && d.isFinite() -> (abs(d - s1) / d).toFloat()
                            d == Double.POSITIVE_INFINITY -> 1.0f
                            else -> 0.0f
                        }
                    }
                }
                if (NativeOpticsSimdBridge.sparsePupilBokehF32Mt(
                        inR = inR, inG = inG, inB = inB,
                        depth = depth, cocMap = cocMap,
                        binStarts = workspace.flatBinStarts,
                        binCounts = workspace.flatBinCounts,
                        binRads = workspace.flatBinRads,
                        numBins = workspace.flatBinStarts.size,
                        tapOff = workspace.flatTapOff,
                        tapDx = workspace.flatTapDx,
                        tapDy = workspace.flatTapDy,
                        tapDist = workspace.flatTapDist,
                        tapW = workspace.flatTapW,
                        width = width, height = height,
                        scaleR = scaleRf, scaleG = scaleGf, scaleB = scaleBf, maxR = maxR,
                        minBokehRadius = MIN_BOKEH_RADIUS_PX,
                        catsEyeEff = profile.effectiveCatsEyeStrength().toFloat(),
                        isLoca = true,
                        outR = outR, outG = outG, outB = outB,
                        threads = nativeThreads(pixelCount),
                    )
                ) {
                    return
                }
            }
            applySparsePupilLoCa(
                inR = inR,
                inG = inG,
                inB = inB,
                depth = depth,
                cocBase = cocMap,
                width = width,
                height = height,
                profile = profile,
                fR = fR,
                fG = fG,
                fB = fB,
                maxR = maxR,
                sparseBins = sparsePupilBins,
                outR = outR,
                outG = outG,
                outB = outB,
            )
            return
        }

        if (shaped && maxBokehRadiusPx <= DIST_LUT_RADIUS &&
            (pupilMaskLut != null || polyScaleLut != null || profile.effectiveBladePolygonStrength() <= MIN_EFFECT_EPSILON) &&
            lensHook == null
        ) {
            applyShapedDepthBokehLoCaFast(
                inR = inR,
                inG = inG,
                inB = inB,
                depth = depth,
                cocBase = cocMap,
                width = width,
                height = height,
                profile = profile,
                fR = fR,
                fG = fG,
                fB = fB,
                maxR = maxR,
                polyScaleLut = polyScaleLut,
                pupilMaskLut = pupilMaskLut,
                pupilRowMinLx = pupilRowMinLx,
                pupilRowMaxLx = pupilRowMaxLx,
                outR = outR,
                outG = outG,
                outB = outB,
            )
            return
        }

        computeCocMap(depth, pixelCount, width, height, profile, fR, maxR, cocMap, lensHook)
        if (shaped) {
            applyShapedDepthBokehSingleChannel(inR, depth, cocMap, width, height, profile, polyScaleLut, pupilMaskLut, outR, lensHook)
        } else {
            applyDepthAwareDiskBlurSingleChannel(inR, depth, cocMap, width, height, outR)
        }

        computeCocMap(depth, pixelCount, width, height, profile, fG, maxR, cocMap, lensHook)
        if (shaped) {
            applyShapedDepthBokehSingleChannel(inG, depth, cocMap, width, height, profile, polyScaleLut, pupilMaskLut, outG, lensHook)
        } else {
            applyDepthAwareDiskBlurSingleChannel(inG, depth, cocMap, width, height, outG)
        }

        computeCocMap(depth, pixelCount, width, height, profile, fB, maxR, cocMap, lensHook)
        if (shaped) {
            applyShapedDepthBokehSingleChannel(inB, depth, cocMap, width, height, profile, polyScaleLut, pupilMaskLut, outB, lensHook)
        } else {
            applyDepthAwareDiskBlurSingleChannel(inB, depth, cocMap, width, height, outB)
        }
    }

    private fun buildPolyScaleLutIfNeeded(
        profile: OpticalLensProfile,
        workspace: OpticalFrameWorkspace,
    ): FloatArray? {
        val polyStrength = profile.effectiveBladePolygonStrength()
        if (polyStrength <= MIN_EFFECT_EPSILON || maxBokehRadiusPx > DIST_LUT_RADIUS) return null
        val lut = workspace.ensurePolyScaleLut(DIST_LUT_SIZE)
        val sector = (2.0 * Math.PI) / profile.apertureBladeCount.toDouble()
        val halfSector = sector * 0.5
        val cosHalfSector = cos(halfSector)
        val oneMinusPoly = 1.0 - polyStrength
        for (i in 0 until DIST_LUT_SIZE) {
            if (DIST_LUT_FLOAT[i] <= 1e-6f) {
                lut[i] = 1.0f
            } else {
                var mod = ATAN2_LUT[i] % sector
                if (mod < 0.0) mod += sector
                val localAngle = mod - halfSector
                val polyScale = cosHalfSector / cos(localAngle).coerceAtLeast(0.1)
                lut[i] = (oneMinusPoly + polyStrength * polyScale).toFloat()
            }
        }
        return lut
    }

    private fun computeCocMap(
        depth: FloatArray,
        pixelCount: Int,
        width: Int,
        height: Int,
        profile: OpticalLensProfile,
        focalLengthMm: Double,
        maxR: Float,
        cocMap: FloatArray,
        lensHook: LensOpticalHook? = null,
    ) {
        val fM = focalLengthMm.coerceAtLeast(1e-3) * 0.001
        val s1 = profile.focusDistanceM
        val pxPerMmRadius = (width.toDouble() / profile.sensorWidthMm) * 0.5

        if (lensHook == null) {
            val denom = (s1 - fM).coerceAtLeast(1e-6)
            val cocScale = ((fM * fM / profile.fNumber) * 1000.0 / denom) * pxPerMmRadius
            val infCoc = (((fM * fM) / (profile.fNumber * denom)) * 1000.0 * pxPerMmRadius).toFloat().coerceIn(0f, maxR)

            OpticalParallelExecutor.parallelStripes(
                totalWork = pixelCount,
                threads = effectiveThreads(pixelCount),
                minChunkSize = 4096,
            ) { start, end ->
                for (i in start until end) {
                    val d = depth[i].toDouble()
                    cocMap[i] = when {
                        d > 0.0 && d.isFinite() -> (abs(d - s1) / d * cocScale).toFloat().coerceIn(0f, maxR)
                        d == Double.POSITIVE_INFINITY -> infCoc
                        else -> 0f
                    }
                }
            }
            return
        }

        val halfW = (width - 1) * 0.5
        val halfH = (height - 1) * 0.5
        val invHalfDiag = 1.0 / max(hypot(halfW, halfH), 1.0)
        val fSqOverFNumMm = (fM * fM / profile.fNumber) * 1000.0 * pxPerMmRadius
        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = effectiveThreads(pixelCount),
            minChunkSize = 16,
        ) { yStart, yEnd ->
            for (y in yStart until yEnd) {
                val ny = (y - halfH) * invHalfDiag
                val rowOff = y * width
                for (x in 0 until width) {
                    val i = rowOff + x
                    val d = depth[i].toDouble()
                    if (d <= 0.0 || d.isNaN()) {
                        cocMap[i] = 0f
                        continue
                    }
                    val nx = (x - halfW) * invHalfDiag
                    val localS1 = lensHook.effectiveFocusDistanceAt(nx, ny, s1).coerceIn(fM + 1e-4, 1e9)
                    val localDenom = (localS1 - fM).coerceAtLeast(1e-6)
                    val localCocScale = fSqOverFNumMm / localDenom
                    cocMap[i] = if (d.isFinite()) {
                        (abs(d - localS1) / d * localCocScale).toFloat().coerceIn(0f, maxR)
                    } else {
                        localCocScale.toFloat().coerceIn(0f, maxR)
                    }
                }
            }
        }
    }

    private fun applyDepthAwareDiskBlurAllChannels(
        inR: FloatArray,
        inG: FloatArray,
        inB: FloatArray,
        depth: FloatArray,
        cocMap: FloatArray,
        width: Int,
        height: Int,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
    ) {
        val distLut = DIST_LUT_FLOAT
        if (NativeOpticsSimdBridge.depthBokehF32Mt(
                inR = inR, inG = inG, inB = inB,
                depth = depth, cocMap = cocMap,
                distLut = distLut, distLutRadius = DIST_LUT_RADIUS,
                width = width, height = height, minBokehRadius = MIN_BOKEH_RADIUS_PX,
                outR = outR, outG = outG, outB = outB,
                threads = nativeThreads(width * height),
            )
        ) {
            return
        }
        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = effectiveThreads(width * height),
            minChunkSize = 8,
        ) { yStart, yEnd ->
            for (y in yStart until yEnd) {
                val rowOffset = y * width
                for (x in 0 until width) {
                    val centerIdx = rowOffset + x
                    val r = cocMap[centerIdx]
                    if (r < MIN_BOKEH_RADIUS_PX) {
                        outR[centerIdx] = inR[centerIdx]
                        outG[centerIdx] = inG[centerIdx]
                        outB[centerIdx] = inB[centerIdx]
                        continue
                    }
                    val centerDepth = depth[centerIdx]
                    val radInt = ceil(r.toDouble()).toInt()
                    val yMin = max(0, y - radInt)
                    val yMax = min(height - 1, y + radInt)
                    val outerLimit = r + 0.5f
                    val outerLimitSq = outerLimit * outerLimit
                    val useLut = radInt <= DIST_LUT_RADIUS

                    var sumR = 0f
                    var sumG = 0f
                    var sumB = 0f
                    var sumW = 0f
                    for (ny in yMin..yMax) {
                        val dy = ny - y
                        val dySq = (dy * dy).toFloat()
                        val remSq = outerLimitSq - dySq
                        if (remSq < 0f) continue
                        val maxDx = floor(sqrt(remSq.toDouble())).toInt()
                        val xMin = max(0, x - maxDx)
                        val xMax = min(width - 1, x + maxDx)
                        val nRow = ny * width
                        if (useLut) {
                            val lutRow = (dy + DIST_LUT_RADIUS) * DIST_LUT_STRIDE + DIST_LUT_RADIUS - x
                            for (nx in xMin..xMax) {
                                val nIdx = nRow + nx
                                val nDepth = depth[nIdx]
                                if (nDepth <= 0f) continue
                                val dist = distLut[lutRow + nx]
                                // Exclude sharp foreground pixels from bleeding into background CoC disks.
                                if (nDepth < centerDepth && cocMap[nIdx] + 0.5f < dist) continue
                                val rawW = outerLimit - dist
                                if (rawW >= 1f) {
                                    sumR += inR[nIdx]
                                    sumG += inG[nIdx]
                                    sumB += inB[nIdx]
                                    sumW += 1f
                                } else if (rawW > 0f) {
                                    sumR += inR[nIdx] * rawW
                                    sumG += inG[nIdx] * rawW
                                    sumB += inB[nIdx] * rawW
                                    sumW += rawW
                                }
                            }
                        } else {
                            for (nx in xMin..xMax) {
                                val dx = (nx - x).toFloat()
                                val distSq = dx * dx + dySq
                                val nIdx = nRow + nx
                                val nDepth = depth[nIdx]
                                if (nDepth <= 0f) continue
                                val dist = sqrt(distSq.toDouble()).toFloat()
                                if (nDepth < centerDepth && cocMap[nIdx] + 0.5f < dist) continue
                                val rawW = outerLimit - dist
                                if (rawW >= 1f) {
                                    sumR += inR[nIdx]
                                    sumG += inG[nIdx]
                                    sumB += inB[nIdx]
                                    sumW += 1f
                                } else if (rawW > 0f) {
                                    sumR += inR[nIdx] * rawW
                                    sumG += inG[nIdx] * rawW
                                    sumB += inB[nIdx] * rawW
                                    sumW += rawW
                                }
                            }
                        }
                    }
                    if (sumW > 0f) {
                        val invW = 1f / sumW
                        outR[centerIdx] = sumR * invW
                        outG[centerIdx] = sumG * invW
                        outB[centerIdx] = sumB * invW
                    } else {
                        outR[centerIdx] = inR[centerIdx]
                        outG[centerIdx] = inG[centerIdx]
                        outB[centerIdx] = inB[centerIdx]
                    }
                }
            }
        }
    }

    private fun applyDepthAwareDiskBlurSingleChannel(
        input: FloatArray,
        depth: FloatArray,
        cocMap: FloatArray,
        width: Int,
        height: Int,
        output: FloatArray,
    ) {
        val distLut = DIST_LUT_FLOAT
        if (NativeOpticsSimdBridge.depthBokehF32Mt(
                inR = input, inG = null, inB = null,
                depth = depth, cocMap = cocMap,
                distLut = distLut, distLutRadius = DIST_LUT_RADIUS,
                width = width, height = height, minBokehRadius = MIN_BOKEH_RADIUS_PX,
                outR = output, outG = null, outB = null,
                threads = nativeThreads(width * height),
            )
        ) {
            return
        }
        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = effectiveThreads(width * height),
            minChunkSize = 8,
        ) { yStart, yEnd ->
            for (y in yStart until yEnd) {
                val rowOffset = y * width
                for (x in 0 until width) {
                    val centerIdx = rowOffset + x
                    val r = cocMap[centerIdx]
                    if (r < MIN_BOKEH_RADIUS_PX) {
                        output[centerIdx] = input[centerIdx]
                        continue
                    }
                    val centerDepth = depth[centerIdx]
                    val radInt = ceil(r.toDouble()).toInt()
                    val yMin = max(0, y - radInt)
                    val yMax = min(height - 1, y + radInt)
                    val outerLimit = r + 0.5f
                    val outerLimitSq = outerLimit * outerLimit
                    val useLut = radInt <= DIST_LUT_RADIUS

                    var sum = 0f
                    var sumW = 0f
                    for (ny in yMin..yMax) {
                        val dy = ny - y
                        val dySq = (dy * dy).toFloat()
                        val remSq = outerLimitSq - dySq
                        if (remSq < 0f) continue
                        val maxDx = floor(sqrt(remSq.toDouble())).toInt()
                        val xMin = max(0, x - maxDx)
                        val xMax = min(width - 1, x + maxDx)
                        val nRow = ny * width
                        if (useLut) {
                            val lutRow = (dy + DIST_LUT_RADIUS) * DIST_LUT_STRIDE + DIST_LUT_RADIUS - x
                            for (nx in xMin..xMax) {
                                val nIdx = nRow + nx
                                val nDepth = depth[nIdx]
                                if (nDepth <= 0f) continue
                                val dist = distLut[lutRow + nx]
                                if (nDepth < centerDepth && cocMap[nIdx] + 0.5f < dist) continue
                                val rawW = outerLimit - dist
                                if (rawW >= 1f) {
                                    sum += input[nIdx]
                                    sumW += 1f
                                } else if (rawW > 0f) {
                                    sum += input[nIdx] * rawW
                                    sumW += rawW
                                }
                            }
                        } else {
                            for (nx in xMin..xMax) {
                                val dx = (nx - x).toFloat()
                                val distSq = dx * dx + dySq
                                val nIdx = nRow + nx
                                val nDepth = depth[nIdx]
                                if (nDepth <= 0f) continue
                                val dist = sqrt(distSq.toDouble()).toFloat()
                                if (nDepth < centerDepth && cocMap[nIdx] + 0.5f < dist) continue
                                val rawW = outerLimit - dist
                                if (rawW >= 1f) {
                                    sum += input[nIdx]
                                    sumW += 1f
                                } else if (rawW > 0f) {
                                    sum += input[nIdx] * rawW
                                    sumW += rawW
                                }
                            }
                        }
                    }
                    output[centerIdx] = if (sumW > 0f) (sum / sumW) else input[centerIdx]
                }
            }
        }
    }

    private fun shapedBokehKernelWeight(
        dx: Double,
        dy: Double,
        dist: Double,
        r: Double,
        polyStrength: Double,
        polyScaleOverride: Double,
        sector: Double,
        halfSector: Double,
        cosHalfSector: Double,
        catsShiftX: Double,
        catsShiftY: Double,
        hasCatsEye: Boolean,
        onionRing: Double,
        rimHighlight: Double,
        pupilMaskLut: FloatArray? = null,
        cxNorm: Double = 0.0,
        cyNorm: Double = 0.0,
        fNumber: Double = 4.0,
        lensHook: LensOpticalHook? = null,
    ): Double {
        var w = if (pupilMaskLut != null) {
            val invR = PUPIL_LUT_RADIUS.toDouble() / max(r, 1e-4)
            val lx = (PUPIL_LUT_RADIUS.toDouble() - dx * invR + 0.5).toInt()
            val ly = (PUPIL_LUT_RADIUS.toDouble() - dy * invR + 0.5).toInt()
            if (lx !in 0 until PUPIL_LUT_STRIDE || ly !in 0 until PUPIL_LUT_STRIDE) 0.0
            else pupilMaskLut[ly * PUPIL_LUT_STRIDE + lx].toDouble()
        } else {
            val edgeLimit = if (polyScaleOverride >= 0.0) {
                r * polyScaleOverride
            } else if (polyStrength > MIN_EFFECT_EPSILON && dist > 1e-6) {
                val theta = atan2(dy, dx)
                var mod = theta % sector
                if (mod < 0.0) mod += sector
                val localAngle = mod - halfSector
                val polyScale = cosHalfSector / cos(localAngle).coerceAtLeast(0.1)
                r * ((1.0 - polyStrength) + polyStrength * polyScale)
            } else {
                r
            }
            (edgeLimit + 0.5 - dist).coerceIn(0.0, 1.0)
        }
        if (w <= 0.0) return 0.0

        if (lensHook != null) {
            val invR = 1.0 / max(r, 1e-4)
            w *= lensHook.pupilWeight(-dx * invR, -dy * invR, cxNorm, cyNorm, fNumber).coerceIn(0.0, 1.0)
            if (w <= 0.0) return 0.0
        }

        if (hasCatsEye) {
            val cdx = dx + catsShiftX
            val cdy = dy + catsShiftY
            val outer = r + 0.5
            val cDistSq = cdx * cdx + cdy * cdy
            if (cDistSq >= outer * outer) return 0.0
            val inner = max(0.0, r - 0.5)
            if (cDistSq > inner * inner) {
                val catW = (outer - sqrt(cDistSq)).coerceIn(0.0, 1.0)
                w *= catW
                if (w <= 0.0) return 0.0
            }
        }

        val u = (dist / max(r, 1e-4)).coerceIn(0.0, 1.0)
        if (rimHighlight > MIN_EFFECT_EPSILON) {
            w *= (1.0 - 0.35 * rimHighlight + rimHighlight * 1.45 * u * u * u)
        }
        if (onionRing > MIN_EFFECT_EPSILON) {
            w *= (1.0 + onionRing * 0.55 * cos(u * Math.PI * 6.0)).coerceAtLeast(0.15)
        }
        return w
    }

    private fun buildRadialBokehModLut(rimHighlight: Double, onionRing: Double): FloatArray? {
        val hasRim = rimHighlight > MIN_EFFECT_EPSILON
        val hasOnion = onionRing > MIN_EFFECT_EPSILON
        if (!hasRim && !hasOnion) return null
        return FloatArray(RADIAL_MOD_LUT_STEPS + 1) { i ->
            val u = i.toDouble() / RADIAL_MOD_LUT_STEPS.toDouble()
            var m = 1.0
            if (hasRim) {
                m *= (1.0 - 0.35 * rimHighlight + rimHighlight * 1.45 * u * u * u)
            }
            if (hasOnion) {
                m *= (1.0 + onionRing * 0.55 * cos(u * Math.PI * 6.0)).coerceAtLeast(0.15)
            }
            m.toFloat()
        }
    }

    /**
     * Ultra-fast sparse non-zero tap convolution for shaped entrance-pupil masks (`STAR_5`, `HEART`,
     * `HEXAGON`, `RING`) with zero opaque-cutout iterations, pre-multiplied radial rim/onion weights,
     * and branchless `centerIdx + tapOff[k]` indexing for interior pixels.
     */
    private fun applySparsePupilAllChannels(
        inR: FloatArray,
        inG: FloatArray,
        inB: FloatArray,
        depth: FloatArray,
        cocMap: FloatArray,
        width: Int,
        height: Int,
        profile: OpticalLensProfile,
        sparseBins: Array<OpticalFrameWorkspace.SparsePupilKernel?>,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
    ) {
        val maxBin = sparseBins.size - 1
        val halfW = (width - 1) * 0.5
        val halfH = (height - 1) * 0.5
        val invHalfDiag = 1.0 / max(hypot(halfW, halfH), 1.0)
        val catsEyeEff = profile.effectiveCatsEyeStrength()
        val hasAnyCatsEye = catsEyeEff > MIN_EFFECT_EPSILON

        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = effectiveThreads(width * height),
            minChunkSize = 8,
        ) { yStart, yEnd ->
            for (y in yStart until yEnd) {
                val rowOffset = y * width
                val cyNorm = (y - halfH) * invHalfDiag
                for (x in 0 until width) {
                    val centerIdx = rowOffset + x
                    val r = cocMap[centerIdx]
                    if (r < MIN_BOKEH_RADIUS_PX) {
                        outR[centerIdx] = inR[centerIdx]
                        outG[centerIdx] = inG[centerIdx]
                        outB[centerIdx] = inB[centerIdx]
                        continue
                    }
                    val bin = (r * 4f + 0.5f).toInt().coerceIn(1, maxBin)
                    val kernel = sparseBins[bin] ?: continue
                    val tapCount = kernel.count
                    if (tapCount == 0) {
                        outR[centerIdx] = inR[centerIdx]
                        outG[centerIdx] = inG[centerIdx]
                        outB[centerIdx] = inB[centerIdx]
                        continue
                    }
                    val centerDepth = depth[centerIdx]
                    val radInt = kernel.radInt
                    val interior = x >= radInt && x < width - radInt && y >= radInt && y < height - radInt
                    val tapOff = kernel.off
                    val tapDist = kernel.dist
                    val tapW = kernel.weight

                    var hasCatsEye = false
                    var catsShiftXf = 0f
                    var catsShiftYf = 0f
                    var outerLimit = 0f
                    var outerLimitSq = 0f
                    var catInnerSq = 0f
                    if (hasAnyCatsEye) {
                        val cxNorm = (x - halfW) * invHalfDiag
                        val rNorm = sqrt(cxNorm * cxNorm + cyNorm * cyNorm).coerceIn(0.0, 1.0)
                        if (rNorm > 0.05) {
                            hasCatsEye = true
                            val shift = catsEyeEff * rNorm * 0.72 * r.toDouble()
                            catsShiftXf = ((cxNorm / rNorm) * shift).toFloat()
                            catsShiftYf = ((cyNorm / rNorm) * shift).toFloat()
                            outerLimit = r + 0.5f
                            outerLimitSq = outerLimit * outerLimit
                            val catInner = max(0f, r - 0.5f)
                            catInnerSq = catInner * catInner
                        }
                    }

                    var sumR = 0f
                    var sumG = 0f
                    var sumB = 0f
                    var sumW = 0f
                    if (!hasCatsEye) {
                        if (interior) {
                            var k = 0
                            while (k < tapCount) {
                                val nIdx = centerIdx + tapOff[k]
                                val nDepth = depth[nIdx]
                                if (nDepth > 0f && (nDepth >= centerDepth || cocMap[nIdx] + 0.5f >= tapDist[k])) {
                                    val w = tapW[k]
                                    sumR += inR[nIdx] * w
                                    sumG += inG[nIdx] * w
                                    sumB += inB[nIdx] * w
                                    sumW += w
                                }
                                k++
                            }
                        } else {
                            val tapDx = kernel.dx
                            val tapDy = kernel.dy
                            var k = 0
                            while (k < tapCount) {
                                val nx = x + tapDx[k]
                                val ny = y + tapDy[k]
                                if (nx in 0 until width && ny in 0 until height) {
                                    val nIdx = ny * width + nx
                                    val nDepth = depth[nIdx]
                                    if (nDepth > 0f && (nDepth >= centerDepth || cocMap[nIdx] + 0.5f >= tapDist[k])) {
                                        val w = tapW[k]
                                        sumR += inR[nIdx] * w
                                        sumG += inG[nIdx] * w
                                        sumB += inB[nIdx] * w
                                        sumW += w
                                    }
                                }
                                k++
                            }
                        }
                    } else {
                        val tapDx = kernel.dx
                        val tapDy = kernel.dy
                        if (interior) {
                            var k = 0
                            while (k < tapCount) {
                                val cdx = tapDx[k].toFloat() + catsShiftXf
                                val cdy = tapDy[k].toFloat() + catsShiftYf
                                val cDistSq = cdx * cdx + cdy * cdy
                                if (cDistSq < outerLimitSq) {
                                    val nIdx = centerIdx + tapOff[k]
                                    val nDepth = depth[nIdx]
                                    if (nDepth > 0f && (nDepth >= centerDepth || cocMap[nIdx] + 0.5f >= tapDist[k])) {
                                        var w = tapW[k]
                                        if (cDistSq > catInnerSq) {
                                            val cw = outerLimit - sqrt(cDistSq)
                                            if (cw > 0f) {
                                                if (cw < 1f) w *= cw
                                                sumR += inR[nIdx] * w; sumG += inG[nIdx] * w; sumB += inB[nIdx] * w; sumW += w
                                            }
                                        } else {
                                            sumR += inR[nIdx] * w; sumG += inG[nIdx] * w; sumB += inB[nIdx] * w; sumW += w
                                        }
                                    }
                                }
                                k++
                            }
                        } else {
                            var k = 0
                            while (k < tapCount) {
                                val cdx = tapDx[k].toFloat() + catsShiftXf
                                val cdy = tapDy[k].toFloat() + catsShiftYf
                                val cDistSq = cdx * cdx + cdy * cdy
                                if (cDistSq < outerLimitSq) {
                                    val nx = x + tapDx[k]
                                    val ny = y + tapDy[k]
                                    if (nx in 0 until width && ny in 0 until height) {
                                        val nIdx = ny * width + nx
                                        val nDepth = depth[nIdx]
                                        if (nDepth > 0f && (nDepth >= centerDepth || cocMap[nIdx] + 0.5f >= tapDist[k])) {
                                            var w = tapW[k]
                                            if (cDistSq > catInnerSq) {
                                                val cw = outerLimit - sqrt(cDistSq)
                                                if (cw > 0f) {
                                                    if (cw < 1f) w *= cw
                                                    sumR += inR[nIdx] * w; sumG += inG[nIdx] * w; sumB += inB[nIdx] * w; sumW += w
                                                }
                                            } else {
                                                sumR += inR[nIdx] * w; sumG += inG[nIdx] * w; sumB += inB[nIdx] * w; sumW += w
                                            }
                                        }
                                    }
                                }
                                k++
                            }
                        }
                    }
                    if (sumW > 0f) {
                        val invW = 1f / sumW
                        outR[centerIdx] = sumR * invW
                        outG[centerIdx] = sumG * invW
                        outB[centerIdx] = sumB * invW
                    } else {
                        outR[centerIdx] = inR[centerIdx]
                        outG[centerIdx] = inG[centerIdx]
                        outB[centerIdx] = inB[centerIdx]
                    }
                }
            }
        }
    }

    private fun evalSparsePupilSingleChannel(
        inPlane: FloatArray,
        depth: FloatArray,
        cocBase: FloatArray,
        scaleF: Float,
        maxR: Float,
        width: Int,
        height: Int,
        x: Int,
        y: Int,
        centerIdx: Int,
        centerDepth: Float,
        r: Float,
        kernel: OpticalFrameWorkspace.SparsePupilKernel,
        hasCatsEye: Boolean,
        catsDirX: Float,
        catsDirY: Float,
    ): Float {
        val tapCount = kernel.count
        if (tapCount == 0) return inPlane[centerIdx]
        val radInt = kernel.radInt
        val interior = x >= radInt && x < width - radInt && y >= radInt && y < height - radInt
        val tapOff = kernel.off
        val tapDist = kernel.dist
        val tapW = kernel.weight
        var sum = 0f
        var sumW = 0f
        if (!hasCatsEye) {
            if (interior) {
                var k = 0
                while (k < tapCount) {
                    val nIdx = centerIdx + tapOff[k]
                    val nDepth = depth[nIdx]
                    if (nDepth > 0f && (nDepth >= centerDepth || min(cocBase[nIdx] * scaleF, maxR) + 0.5f >= tapDist[k])) {
                        val w = tapW[k]
                        sum += inPlane[nIdx] * w
                        sumW += w
                    }
                    k++
                }
            } else {
                val tapDx = kernel.dx
                val tapDy = kernel.dy
                var k = 0
                while (k < tapCount) {
                    val nx = x + tapDx[k]
                    val ny = y + tapDy[k]
                    if (nx in 0 until width && ny in 0 until height) {
                        val nIdx = ny * width + nx
                        val nDepth = depth[nIdx]
                        if (nDepth > 0f && (nDepth >= centerDepth || min(cocBase[nIdx] * scaleF, maxR) + 0.5f >= tapDist[k])) {
                            val w = tapW[k]
                            sum += inPlane[nIdx] * w
                            sumW += w
                        }
                    }
                    k++
                }
            }
        } else {
            val tapDx = kernel.dx
            val tapDy = kernel.dy
            val catsShiftX = catsDirX * r
            val catsShiftY = catsDirY * r
            val outerLimit = r + 0.5f
            val outerLimitSq = outerLimit * outerLimit
            val catInner = max(0f, r - 0.5f)
            val catInnerSq = catInner * catInner
            if (interior) {
                var k = 0
                while (k < tapCount) {
                    val cdx = tapDx[k].toFloat() + catsShiftX
                    val cdy = tapDy[k].toFloat() + catsShiftY
                    val cDistSq = cdx * cdx + cdy * cdy
                    if (cDistSq < outerLimitSq) {
                        val nIdx = centerIdx + tapOff[k]
                        val nDepth = depth[nIdx]
                        if (nDepth > 0f && (nDepth >= centerDepth || min(cocBase[nIdx] * scaleF, maxR) + 0.5f >= tapDist[k])) {
                            var w = tapW[k]
                            if (cDistSq > catInnerSq) {
                                val cw = outerLimit - sqrt(cDistSq)
                                if (cw > 0f) {
                                    if (cw < 1f) w *= cw
                                    sum += inPlane[nIdx] * w; sumW += w
                                }
                            } else {
                                sum += inPlane[nIdx] * w; sumW += w
                            }
                        }
                    }
                    k++
                }
            } else {
                var k = 0
                while (k < tapCount) {
                    val cdx = tapDx[k].toFloat() + catsShiftX
                    val cdy = tapDy[k].toFloat() + catsShiftY
                    val cDistSq = cdx * cdx + cdy * cdy
                    if (cDistSq < outerLimitSq) {
                        val nx = x + tapDx[k]
                        val ny = y + tapDy[k]
                        if (nx in 0 until width && ny in 0 until height) {
                            val nIdx = ny * width + nx
                            val nDepth = depth[nIdx]
                            if (nDepth > 0f && (nDepth >= centerDepth || min(cocBase[nIdx] * scaleF, maxR) + 0.5f >= tapDist[k])) {
                                var w = tapW[k]
                                if (cDistSq > catInnerSq) {
                                    val cw = outerLimit - sqrt(cDistSq)
                                    if (cw > 0f) {
                                        if (cw < 1f) w *= cw
                                        sum += inPlane[nIdx] * w; sumW += w
                                    }
                                } else {
                                    sum += inPlane[nIdx] * w; sumW += w
                                }
                            }
                        }
                    }
                    k++
                }
            }
        }
        return if (sumW > 0f) sum / sumW else inPlane[centerIdx]
    }

    private fun applySparsePupilLoCa(
        inR: FloatArray,
        inG: FloatArray,
        inB: FloatArray,
        depth: FloatArray,
        cocBase: FloatArray,
        width: Int,
        height: Int,
        profile: OpticalLensProfile,
        fR: Double,
        fG: Double,
        fB: Double,
        maxR: Float,
        sparseBins: Array<OpticalFrameWorkspace.SparsePupilKernel?>,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
    ) {
        val pixelCount = width * height
        val maxBin = sparseBins.size - 1
        val s1 = profile.focusDistanceM
        val pxPerMmRadius = (width.toDouble() / profile.sensorWidthMm) * 0.5
        fun scaleFor(focalMm: Double): Float {
            val fM = focalMm.coerceAtLeast(1e-3) * 0.001
            val denom = (s1 - fM).coerceAtLeast(1e-6)
            return (((fM * fM / profile.fNumber) * 1000.0 / denom) * pxPerMmRadius).toFloat()
        }
        val scaleRf = scaleFor(fR)
        val scaleGf = scaleFor(fG)
        val scaleBf = scaleFor(fB)
        val threads = effectiveThreads(pixelCount)

        OpticalParallelExecutor.parallelStripes(
            totalWork = pixelCount,
            threads = threads,
            minChunkSize = 4096,
        ) { start, end ->
            for (i in start until end) {
                val d = depth[i].toDouble()
                cocBase[i] = when {
                    d > 0.0 && d.isFinite() -> (abs(d - s1) / d).toFloat()
                    d == Double.POSITIVE_INFINITY -> 1.0f
                    else -> 0.0f
                }
            }
        }

        val halfW = (width - 1) * 0.5
        val halfH = (height - 1) * 0.5
        val invHalfDiag = 1.0 / max(hypot(halfW, halfH), 1.0)
        val catsEyeEff = profile.effectiveCatsEyeStrength()
        val hasAnyCatsEye = catsEyeEff > MIN_EFFECT_EPSILON

        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = threads,
            minChunkSize = 8,
        ) { yStart, yEnd ->
            for (y in yStart until yEnd) {
                val rowOffset = y * width
                val cyNorm = (y - halfH) * invHalfDiag
                for (x in 0 until width) {
                    val centerIdx = rowOffset + x
                    val baseC = cocBase[centerIdx]
                    val rR = (baseC * scaleRf).coerceIn(0f, maxR)
                    val rG = (baseC * scaleGf).coerceIn(0f, maxR)
                    val rB = (baseC * scaleBf).coerceIn(0f, maxR)
                    val rMax = max(rR, max(rG, rB))
                    if (rMax < MIN_BOKEH_RADIUS_PX) {
                        outR[centerIdx] = inR[centerIdx]
                        outG[centerIdx] = inG[centerIdx]
                        outB[centerIdx] = inB[centerIdx]
                        continue
                    }
                    val centerDepth = depth[centerIdx]
                    var hasCatsEye = false
                    var catsDirX = 0f
                    var catsDirY = 0f
                    if (hasAnyCatsEye) {
                        val cxNorm = (x - halfW) * invHalfDiag
                        val rNorm = sqrt(cxNorm * cxNorm + cyNorm * cyNorm).coerceIn(0.0, 1.0)
                        if (rNorm > 0.05) {
                            hasCatsEye = true
                            val factor = (catsEyeEff * rNorm * 0.72).toFloat()
                            catsDirX = ((cxNorm / rNorm) * factor).toFloat()
                            catsDirY = ((cyNorm / rNorm) * factor).toFloat()
                        }
                    }

                    val binR = if (rR >= MIN_BOKEH_RADIUS_PX) (rR * 4f + 0.5f).toInt().coerceIn(1, maxBin) else 0
                    val binG = if (rG >= MIN_BOKEH_RADIUS_PX) (rG * 4f + 0.5f).toInt().coerceIn(1, maxBin) else 0
                    val binB = if (rB >= MIN_BOKEH_RADIUS_PX) (rB * 4f + 0.5f).toInt().coerceIn(1, maxBin) else 0

                    if (binR > 0 && binR == binG && binG == binB) {
                        val kernel = sparseBins[binG]
                        if (kernel == null || kernel.count == 0) {
                            outR[centerIdx] = inR[centerIdx]; outG[centerIdx] = inG[centerIdx]; outB[centerIdx] = inB[centerIdx]
                            continue
                        }
                        val tapCount = kernel.count
                        val radInt = kernel.radInt
                        val interior = x >= radInt && x < width - radInt && y >= radInt && y < height - radInt
                        val tapOff = kernel.off
                        val tapDist = kernel.dist
                        val tapW = kernel.weight
                        var sumR = 0f; var sumG = 0f; var sumB = 0f; var sumW = 0f
                        if (!hasCatsEye) {
                            if (interior) {
                                var k = 0
                                while (k < tapCount) {
                                    val nIdx = centerIdx + tapOff[k]
                                    val nDepth = depth[nIdx]
                                    if (nDepth > 0f && (nDepth >= centerDepth || min(cocBase[nIdx] * scaleGf, maxR) + 0.5f >= tapDist[k])) {
                                        val w = tapW[k]
                                        sumR += inR[nIdx] * w; sumG += inG[nIdx] * w; sumB += inB[nIdx] * w; sumW += w
                                    }
                                    k++
                                }
                            } else {
                                val tapDx = kernel.dx; val tapDy = kernel.dy
                                var k = 0
                                while (k < tapCount) {
                                    val nx = x + tapDx[k]; val ny = y + tapDy[k]
                                    if (nx in 0 until width && ny in 0 until height) {
                                        val nIdx = ny * width + nx
                                        val nDepth = depth[nIdx]
                                        if (nDepth > 0f && (nDepth >= centerDepth || min(cocBase[nIdx] * scaleGf, maxR) + 0.5f >= tapDist[k])) {
                                            val w = tapW[k]
                                            sumR += inR[nIdx] * w; sumG += inG[nIdx] * w; sumB += inB[nIdx] * w; sumW += w
                                        }
                                    }
                                    k++
                                }
                            }
                        } else {
                            val tapDx = kernel.dx; val tapDy = kernel.dy
                            val catsShiftX = catsDirX * rG; val catsShiftY = catsDirY * rG
                            val outerLimit = rG + 0.5f; val outerLimitSq = outerLimit * outerLimit
                            val catInner = max(0f, rG - 0.5f); val catInnerSq = catInner * catInner
                            if (interior) {
                                var k = 0
                                while (k < tapCount) {
                                    val cdx = tapDx[k].toFloat() + catsShiftX
                                    val cdy = tapDy[k].toFloat() + catsShiftY
                                    val cDistSq = cdx * cdx + cdy * cdy
                                    if (cDistSq < outerLimitSq) {
                                        val nIdx = centerIdx + tapOff[k]
                                        val nDepth = depth[nIdx]
                                        if (nDepth > 0f && (nDepth >= centerDepth || min(cocBase[nIdx] * scaleGf, maxR) + 0.5f >= tapDist[k])) {
                                            var w = tapW[k]
                                            if (cDistSq > catInnerSq) {
                                                val cw = outerLimit - sqrt(cDistSq)
                                                if (cw > 0f) {
                                                    if (cw < 1f) w *= cw
                                                    sumR += inR[nIdx] * w; sumG += inG[nIdx] * w; sumB += inB[nIdx] * w; sumW += w
                                                }
                                            } else {
                                                sumR += inR[nIdx] * w; sumG += inG[nIdx] * w; sumB += inB[nIdx] * w; sumW += w
                                            }
                                        }
                                    }
                                    k++
                                }
                            } else {
                                var k = 0
                                while (k < tapCount) {
                                    val cdx = tapDx[k].toFloat() + catsShiftX
                                    val cdy = tapDy[k].toFloat() + catsShiftY
                                    val cDistSq = cdx * cdx + cdy * cdy
                                    if (cDistSq < outerLimitSq) {
                                        val nx = x + tapDx[k]; val ny = y + tapDy[k]
                                        if (nx in 0 until width && ny in 0 until height) {
                                            val nIdx = ny * width + nx
                                            val nDepth = depth[nIdx]
                                            if (nDepth > 0f && (nDepth >= centerDepth || min(cocBase[nIdx] * scaleGf, maxR) + 0.5f >= tapDist[k])) {
                                                var w = tapW[k]
                                                if (cDistSq > catInnerSq) {
                                                    val cw = outerLimit - sqrt(cDistSq)
                                                    if (cw > 0f) {
                                                        if (cw < 1f) w *= cw
                                                        sumR += inR[nIdx] * w; sumG += inG[nIdx] * w; sumB += inB[nIdx] * w; sumW += w
                                                    }
                                                } else {
                                                    sumR += inR[nIdx] * w; sumG += inG[nIdx] * w; sumB += inB[nIdx] * w; sumW += w
                                                }
                                            }
                                        }
                                    }
                                    k++
                                }
                            }
                        }
                        if (sumW > 0f) {
                            val invW = 1f / sumW
                            outR[centerIdx] = sumR * invW; outG[centerIdx] = sumG * invW; outB[centerIdx] = sumB * invW
                        } else {
                            outR[centerIdx] = inR[centerIdx]; outG[centerIdx] = inG[centerIdx]; outB[centerIdx] = inB[centerIdx]
                        }
                    } else {
                        val kR = if (binR > 0) sparseBins[binR] else null
                        val kG = if (binG > 0) sparseBins[binG] else null
                        val kB = if (binB > 0) sparseBins[binB] else null
                        outR[centerIdx] = if (kR != null) evalSparsePupilSingleChannel(inR, depth, cocBase, scaleRf, maxR, width, height, x, y, centerIdx, centerDepth, rR, kR, hasCatsEye, catsDirX, catsDirY) else inR[centerIdx]
                        outG[centerIdx] = if (kG != null) evalSparsePupilSingleChannel(inG, depth, cocBase, scaleGf, maxR, width, height, x, y, centerIdx, centerDepth, rG, kG, hasCatsEye, catsDirX, catsDirY) else inG[centerIdx]
                        outB[centerIdx] = if (kB != null) evalSparsePupilSingleChannel(inB, depth, cocBase, scaleBf, maxR, width, height, x, y, centerIdx, centerDepth, rB, kB, hasCatsEye, catsDirX, catsDirY) else inB[centerIdx]
                    }
                }
            }
        }
    }

    private fun applyShapedDepthBokehAllChannels(
        inR: FloatArray,
        inG: FloatArray,
        inB: FloatArray,
        depth: FloatArray,
        cocMap: FloatArray,
        width: Int,
        height: Int,
        profile: OpticalLensProfile,
        polyScaleLut: FloatArray?,
        pupilMaskLut: FloatArray?,
        pupilRowMinLx: IntArray?,
        pupilRowMaxLx: IntArray?,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
        lensHook: LensOpticalHook? = null,
    ) {
        val catsEyeEff = profile.effectiveCatsEyeStrength()
        val onionRing = profile.bokehOnionRing
        val rimHighlight = profile.bokehRimHighlight
        val radialLut = buildRadialBokehModLut(rimHighlight, onionRing)
        val distLut = DIST_LUT_FLOAT
        if (pupilMaskLut == null && lensHook == null && maxBokehRadiusPx <= DIST_LUT_RADIUS &&
            (polyScaleLut != null || profile.effectiveBladePolygonStrength() <= MIN_EFFECT_EPSILON) &&
            NativeOpticsSimdBridge.isShapedBokehAvailable
        ) {
            if (NativeOpticsSimdBridge.shapedBokehF32Mt(
                    inR = inR, inG = inG, inB = inB,
                    depth = depth, cocBase = cocMap,
                    distLut = distLut, distLutRadius = DIST_LUT_RADIUS,
                    polyScaleLut = polyScaleLut,
                    radialLut = radialLut, radialModSteps = RADIAL_MOD_LUT_STEPS,
                    width = width, height = height,
                    scaleR = 1f, scaleG = 1f, scaleB = 1f, maxR = maxBokehRadiusPx.toFloat(),
                    minBokehRadius = MIN_BOKEH_RADIUS_PX,
                    catsEyeEff = catsEyeEff.toFloat(),
                    isLoca = false,
                    outR = outR, outG = outG, outB = outB,
                    threads = nativeThreads(width * height),
                )
            ) {
                return
            }
        }
        // Fast pure-Float LUT path for aperture pupil bokeh masks (STAR_5 / HEART / HEXAGON / RING),
        // including cat's-eye vignetting, rim-highlight / onion-ring radial LUT modulation, and
        // per-row active span culling (skips ~70-85% of opaque cutout pixels with zero trig calls).
        if (pupilMaskLut != null && lensHook == null) {
            val halfW = (width - 1) * 0.5
            val halfH = (height - 1) * 0.5
            val invHalfDiag = 1.0 / max(hypot(halfW, halfH), 1.0)
            val hasAnyCatsEye = catsEyeEff > MIN_EFFECT_EPSILON
            val hasRowSpans = pupilRowMinLx != null && pupilRowMaxLx != null
            OpticalParallelExecutor.parallelStripes(
                totalWork = height,
                threads = effectiveThreads(width * height),
                minChunkSize = 8,
            ) { yStart, yEnd ->
                for (y in yStart until yEnd) {
                    val rowOffset = y * width
                    val cyNorm = (y - halfH) * invHalfDiag
                    for (x in 0 until width) {
                        val centerIdx = rowOffset + x
                        val r = cocMap[centerIdx]
                        if (r < MIN_BOKEH_RADIUS_PX) {
                            outR[centerIdx] = inR[centerIdx]
                            outG[centerIdx] = inG[centerIdx]
                            outB[centerIdx] = inB[centerIdx]
                            continue
                        }
                        val centerDepth = depth[centerIdx]
                        val radInt = ceil(r.toDouble()).toInt()
                        val yMin = max(0, y - radInt)
                        val yMax = min(height - 1, y + radInt)
                        val outerLimit = r + 0.5f
                        val outerLimitSq = outerLimit * outerLimit
                        val catInnerF = max(0f, r - 0.5f)
                        val catInnerSqF = catInnerF * catInnerF
                        val useLut = radInt <= DIST_LUT_RADIUS
                        val safeR = max(r, 1e-4f)
                        val invR = PUPIL_LUT_RADIUS.toFloat() / safeR
                        val rOverLut = safeR / PUPIL_LUT_RADIUS.toFloat()
                        val invRadialScale = RADIAL_MOD_LUT_STEPS.toFloat() / safeR

                        var hasCatsEye = false
                        var catsShiftXf = 0f
                        var catsShiftYf = 0f
                        if (hasAnyCatsEye) {
                            val cxNorm = (x - halfW) * invHalfDiag
                            val rNorm = sqrt(cxNorm * cxNorm + cyNorm * cyNorm).coerceIn(0.0, 1.0)
                            if (rNorm > 0.05) {
                                hasCatsEye = true
                                val shift = catsEyeEff * rNorm * 0.72 * r.toDouble()
                                catsShiftXf = ((cxNorm / rNorm) * shift).toFloat()
                                catsShiftYf = ((cyNorm / rNorm) * shift).toFloat()
                            }
                        }

                        var sumR = 0f
                        var sumG = 0f
                        var sumB = 0f
                        var sumW = 0f
                        for (ny in yMin..yMax) {
                            val dyInt = ny - y
                            val ly = (PUPIL_LUT_RADIUS + 0.5f - dyInt * invR).toInt()
                            if (ly !in 0 until PUPIL_LUT_STRIDE) continue
                            val minLxRow = if (hasRowSpans) pupilRowMinLx!![ly] else 0
                            val maxLxRow = if (hasRowSpans) pupilRowMaxLx!![ly] else PUPIL_LUT_STRIDE - 1
                            if (minLxRow > maxLxRow) continue
                            val dySq = (dyInt * dyInt).toFloat()
                            val remSq = outerLimitSq - dySq
                            if (remSq < 0f) continue
                            val maxDx = floor(sqrt(remSq.toDouble())).toInt()
                            var xMin = max(0, x - maxDx)
                            var xMax = min(width - 1, x + maxDx)
                            if (hasRowSpans) {
                                val spanMinDx = floor((PUPIL_LUT_RADIUS - maxLxRow - 1) * rOverLut).toInt()
                                val spanMaxDx = ceil((PUPIL_LUT_RADIUS - minLxRow + 1) * rOverLut).toInt()
                                if (x + spanMinDx > xMin) xMin = x + spanMinDx
                                if (x + spanMaxDx < xMax) xMax = x + spanMaxDx
                                if (xMin > xMax) continue
                            }
                            val nRow = ny * width
                            val pLutRow = ly * PUPIL_LUT_STRIDE
                            val dLutRow = if (useLut) (dyInt + DIST_LUT_RADIUS) * DIST_LUT_STRIDE + DIST_LUT_RADIUS - x else 0
                            val cdy = dyInt.toFloat() + catsShiftYf
                            val cdySq = cdy * cdy
                            for (nx in xMin..xMax) {
                                val dxInt = nx - x
                                val lx = (PUPIL_LUT_RADIUS + 0.5f - dxInt * invR).toInt()
                                if (lx !in minLxRow..maxLxRow) continue
                                var w = pupilMaskLut[pLutRow + lx]
                                if (w <= 0f) continue
                                val nIdx = nRow + nx
                                val nDepth = depth[nIdx]
                                if (nDepth <= 0f) continue
                                val dist = if (nDepth < centerDepth || radialLut != null) {
                                    if (useLut) distLut[dLutRow + nx] else sqrt((dxInt * dxInt).toDouble() + dySq).toFloat()
                                } else 0f
                                if (nDepth < centerDepth && cocMap[nIdx] + 0.5f < dist) continue
                                if (hasCatsEye) {
                                    val cdx = dxInt.toFloat() + catsShiftXf
                                    val cDistSq = cdx * cdx + cdySq
                                    if (cDistSq >= outerLimitSq) continue
                                    if (cDistSq > catInnerSqF) {
                                        val catW = outerLimit - sqrt(cDistSq.toDouble()).toFloat()
                                        if (catW <= 0f) continue
                                        if (catW < 1f) w *= catW
                                    }
                                }
                                if (radialLut != null) {
                                    val uIdx = (dist * invRadialScale + 0.5f).toInt().coerceIn(0, RADIAL_MOD_LUT_STEPS)
                                    w *= radialLut[uIdx]
                                }
                                sumR += inR[nIdx] * w
                                sumG += inG[nIdx] * w
                                sumB += inB[nIdx] * w
                                sumW += w
                            }
                        }
                        if (sumW > 0f) {
                            val invW = 1f / sumW
                            outR[centerIdx] = sumR * invW
                            outG[centerIdx] = sumG * invW
                            outB[centerIdx] = sumB * invW
                        } else {
                            outR[centerIdx] = inR[centerIdx]
                            outG[centerIdx] = inG[centerIdx]
                            outB[centerIdx] = inB[centerIdx]
                        }
                    }
                }
            }
            return
        }

        val halfW = (width - 1) * 0.5
        val halfH = (height - 1) * 0.5
        val invHalfDiag = 1.0 / max(hypot(halfW, halfH), 1.0)
        val polyStrength = profile.effectiveBladePolygonStrength()
        val sector = (2.0 * Math.PI) / profile.apertureBladeCount.toDouble()
        val halfSector = sector * 0.5
        val cosHalfSector = cos(halfSector)

        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = effectiveThreads(width * height),
            minChunkSize = 8,
        ) { yStart, yEnd ->
            for (y in yStart until yEnd) {
                val rowOffset = y * width
                val cyNorm = (y - halfH) * invHalfDiag
                for (x in 0 until width) {
                    val centerIdx = rowOffset + x
                    val r = cocMap[centerIdx]
                    if (r < MIN_BOKEH_RADIUS_PX) {
                        outR[centerIdx] = inR[centerIdx]
                        outG[centerIdx] = inG[centerIdx]
                        outB[centerIdx] = inB[centerIdx]
                        continue
                    }
                    val rD = r.toDouble()
                    val centerDepth = depth[centerIdx]
                    val radInt = ceil(rD).toInt()
                    val yMin = max(0, y - radInt)
                    val yMax = min(height - 1, y + radInt)
                    val outerLimit = rD + 0.5
                    val outerLimitSq = outerLimit * outerLimit
                    val useLut = radInt <= DIST_LUT_RADIUS

                    val cxNorm = (x - halfW) * invHalfDiag
                    val hasCatsEye: Boolean
                    val catsShiftX: Double
                    val catsShiftY: Double
                    if (catsEyeEff > MIN_EFFECT_EPSILON) {
                        val rNorm = sqrt(cxNorm * cxNorm + cyNorm * cyNorm).coerceIn(0.0, 1.0)
                        hasCatsEye = rNorm > 0.05
                        if (hasCatsEye) {
                            val shift = catsEyeEff * rNorm * 0.72 * rD
                            catsShiftX = (cxNorm / rNorm) * shift
                            catsShiftY = (cyNorm / rNorm) * shift
                        } else {
                            catsShiftX = 0.0
                            catsShiftY = 0.0
                        }
                    } else {
                        hasCatsEye = false
                        catsShiftX = 0.0
                        catsShiftY = 0.0
                    }

                    // Fast LUT path for circular or polygonal-blade shaped bokeh (including cat's-eye,
                    // rim highlight, and onion-ring): avoids per-neighbor function dispatch, Double
                    // conversions, 90% of sqrt(), and 100% of cos().
                    if (useLut && (polyScaleLut != null || polyStrength <= MIN_EFFECT_EPSILON) && pupilMaskLut == null && lensHook == null) {
                        var sumRf = 0f
                        var sumGf = 0f
                        var sumBf = 0f
                        var sumWf = 0f
                        val outerLimitF = r + 0.5f
                        val outerLimitSqF = outerLimitF * outerLimitF
                        val catInnerF = max(0f, r - 0.5f)
                        val catInnerSqF = catInnerF * catInnerF
                        val catsShiftXf = catsShiftX.toFloat()
                        val catsShiftYf = catsShiftY.toFloat()
                        val invRadialScale = RADIAL_MOD_LUT_STEPS.toFloat() / max(r, 1e-4f)
                        val hasPoly = polyScaleLut != null
                        for (ny in yMin..yMax) {
                            val dyInt = ny - y
                            val dyFloat = dyInt.toFloat()
                            val remSqF = outerLimitSqF - dyFloat * dyFloat
                            if (remSqF < 0f) continue
                            val maxDx = floor(sqrt(remSqF.toDouble())).toInt()
                            val xMin = max(0, x - maxDx)
                            val xMax = min(width - 1, x + maxDx)
                            val nRow = ny * width
                            val lutRow = (dyInt + DIST_LUT_RADIUS) * DIST_LUT_STRIDE + DIST_LUT_RADIUS - x
                            val cdy = dyFloat + catsShiftYf
                            val cdySq = cdy * cdy
                            for (nx in xMin..xMax) {
                                val nIdx = nRow + nx
                                val nDepth = depth[nIdx]
                                if (nDepth <= 0f) continue
                                val lutIdx = lutRow + nx
                                val dist = distLut[lutIdx]
                                if (nDepth < centerDepth && cocMap[nIdx] + 0.5f < dist) continue
                                val rawW = if (hasPoly) (r * polyScaleLut[lutIdx] + 0.5f - dist) else (outerLimitF - dist)
                                if (rawW <= 0f) continue
                                var wf = if (rawW >= 1f) 1f else rawW
                                if (hasCatsEye) {
                                    val cdx = (nx - x).toFloat() + catsShiftXf
                                    val cDistSq = cdx * cdx + cdySq
                                    if (cDistSq >= outerLimitSqF) continue
                                    if (cDistSq > catInnerSqF) {
                                        val catW = outerLimitF - sqrt(cDistSq.toDouble()).toFloat()
                                        if (catW <= 0f) continue
                                        if (catW < 1f) wf *= catW
                                    }
                                }
                                if (radialLut != null) {
                                    val uIdx = (dist * invRadialScale + 0.5f).toInt().coerceIn(0, RADIAL_MOD_LUT_STEPS)
                                    wf *= radialLut[uIdx]
                                }
                                sumRf += inR[nIdx] * wf
                                sumGf += inG[nIdx] * wf
                                sumBf += inB[nIdx] * wf
                                sumWf += wf
                            }
                        }
                        if (sumWf > 0f) {
                            val invW = 1f / sumWf
                            outR[centerIdx] = sumRf * invW
                            outG[centerIdx] = sumGf * invW
                            outB[centerIdx] = sumBf * invW
                        } else {
                            outR[centerIdx] = inR[centerIdx]
                            outG[centerIdx] = inG[centerIdx]
                            outB[centerIdx] = inB[centerIdx]
                        }
                        continue
                    }

                    var sumR = 0.0
                    var sumG = 0.0
                    var sumB = 0.0
                    var sumW = 0.0
                    for (ny in yMin..yMax) {
                        val dyInt = ny - y
                        val dy = dyInt.toDouble()
                        val dySq = dy * dy
                        val remSq = outerLimitSq - dySq
                        if (remSq < 0.0) continue
                        val maxDx = floor(sqrt(remSq)).toInt()
                        val xMin = max(0, x - maxDx)
                        val xMax = min(width - 1, x + maxDx)
                        val nRow = ny * width
                        val lutRow = if (useLut) (dyInt + DIST_LUT_RADIUS) * DIST_LUT_STRIDE + DIST_LUT_RADIUS - x else 0
                        for (nx in xMin..xMax) {
                            val nIdx = nRow + nx
                            val nDepth = depth[nIdx]
                            if (nDepth <= 0f) continue
                            val dx = (nx - x).toDouble()
                            val dist = if (useLut) distLut[lutRow + nx].toDouble() else sqrt(dx * dx + dySq)
                            if (nDepth < centerDepth && cocMap[nIdx] + 0.5 < dist) continue
                            val polyOverride = if (useLut && polyScaleLut != null) polyScaleLut[lutRow + nx].toDouble() else -1.0
                            val w = shapedBokehKernelWeight(
                                dx = dx,
                                dy = dy,
                                dist = dist,
                                r = rD,
                                polyStrength = polyStrength,
                                polyScaleOverride = polyOverride,
                                sector = sector,
                                halfSector = halfSector,
                                cosHalfSector = cosHalfSector,
                                catsShiftX = catsShiftX,
                                catsShiftY = catsShiftY,
                                hasCatsEye = hasCatsEye,
                                onionRing = onionRing,
                                rimHighlight = rimHighlight,
                                pupilMaskLut = pupilMaskLut,
                                cxNorm = cxNorm,
                                cyNorm = cyNorm,
                                fNumber = profile.fNumber,
                                lensHook = lensHook,
                            )
                            if (w <= 0.0) continue
                            sumR += inR[nIdx] * w
                            sumG += inG[nIdx] * w
                            sumB += inB[nIdx] * w
                            sumW += w
                        }
                    }
                    if (sumW > 0.0) {
                        val invW = 1.0 / sumW
                        outR[centerIdx] = (sumR * invW).toFloat()
                        outG[centerIdx] = (sumG * invW).toFloat()
                        outB[centerIdx] = (sumB * invW).toFloat()
                    } else {
                        outR[centerIdx] = inR[centerIdx]
                        outG[centerIdx] = inG[centerIdx]
                        outB[centerIdx] = inB[centerIdx]
                    }
                }
            }
        }
    }

    private fun applyShapedDepthBokehSingleChannel(
        input: FloatArray,
        depth: FloatArray,
        cocMap: FloatArray,
        width: Int,
        height: Int,
        profile: OpticalLensProfile,
        polyScaleLut: FloatArray?,
        pupilMaskLut: FloatArray?,
        output: FloatArray,
        lensHook: LensOpticalHook? = null,
    ) {
        val halfW = (width - 1) * 0.5
        val halfH = (height - 1) * 0.5
        val invHalfDiag = 1.0 / max(hypot(halfW, halfH), 1.0)
        val polyStrength = profile.effectiveBladePolygonStrength()
        val sector = (2.0 * Math.PI) / profile.apertureBladeCount.toDouble()
        val halfSector = sector * 0.5
        val cosHalfSector = cos(halfSector)
        val catsEyeEff = profile.effectiveCatsEyeStrength()
        val onionRing = profile.bokehOnionRing
        val rimHighlight = profile.bokehRimHighlight
        val hasOnion = onionRing > MIN_EFFECT_EPSILON
        val hasRim = rimHighlight > MIN_EFFECT_EPSILON
        val radialLut = buildRadialBokehModLut(rimHighlight, onionRing)
        val distLut = DIST_LUT_FLOAT

        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = effectiveThreads(width * height),
            minChunkSize = 8,
        ) { yStart, yEnd ->
            for (y in yStart until yEnd) {
                val rowOffset = y * width
                val cyNorm = (y - halfH) * invHalfDiag
                for (x in 0 until width) {
                    val centerIdx = rowOffset + x
                    val r = cocMap[centerIdx]
                    if (r < MIN_BOKEH_RADIUS_PX) {
                        output[centerIdx] = input[centerIdx]
                        continue
                    }
                    val rD = r.toDouble()
                    val centerDepth = depth[centerIdx]
                    val radInt = ceil(rD).toInt()
                    val yMin = max(0, y - radInt)
                    val yMax = min(height - 1, y + radInt)
                    val outerLimit = rD + 0.5
                    val outerLimitSq = outerLimit * outerLimit
                    val useLut = radInt <= DIST_LUT_RADIUS

                    val cxNorm = (x - halfW) * invHalfDiag
                    val hasCatsEye: Boolean
                    val catsShiftX: Double
                    val catsShiftY: Double
                    if (catsEyeEff > MIN_EFFECT_EPSILON) {
                        val rNorm = sqrt(cxNorm * cxNorm + cyNorm * cyNorm).coerceIn(0.0, 1.0)
                        hasCatsEye = rNorm > 0.05
                        if (hasCatsEye) {
                            val shift = catsEyeEff * rNorm * 0.72 * rD
                            catsShiftX = (cxNorm / rNorm) * shift
                            catsShiftY = (cyNorm / rNorm) * shift
                        } else {
                            catsShiftX = 0.0
                            catsShiftY = 0.0
                        }
                    } else {
                        hasCatsEye = false
                        catsShiftX = 0.0
                        catsShiftY = 0.0
                    }

                    if (useLut && (polyScaleLut != null || polyStrength <= MIN_EFFECT_EPSILON) && pupilMaskLut == null && lensHook == null) {
                        var sumF = 0f
                        var sumWf = 0f
                        val outerLimitF = r + 0.5f
                        val outerLimitSqF = outerLimitF * outerLimitF
                        val catInnerF = max(0f, r - 0.5f)
                        val catInnerSqF = catInnerF * catInnerF
                        val catsShiftXf = catsShiftX.toFloat()
                        val catsShiftYf = catsShiftY.toFloat()
                        val invRadialScale = RADIAL_MOD_LUT_STEPS.toFloat() / max(r, 1e-4f)
                        val hasPoly = polyScaleLut != null
                        for (ny in yMin..yMax) {
                            val dyInt = ny - y
                            val dyFloat = dyInt.toFloat()
                            val remSqF = outerLimitSqF - dyFloat * dyFloat
                            if (remSqF < 0f) continue
                            val maxDx = floor(sqrt(remSqF.toDouble())).toInt()
                            val xMin = max(0, x - maxDx)
                            val xMax = min(width - 1, x + maxDx)
                            val nRow = ny * width
                            val lutRow = (dyInt + DIST_LUT_RADIUS) * DIST_LUT_STRIDE + DIST_LUT_RADIUS - x
                            val cdy = dyFloat + catsShiftYf
                            val cdySq = cdy * cdy
                            for (nx in xMin..xMax) {
                                val nIdx = nRow + nx
                                val nDepth = depth[nIdx]
                                if (nDepth <= 0f) continue
                                val lutIdx = lutRow + nx
                                val dist = distLut[lutIdx]
                                if (nDepth < centerDepth && cocMap[nIdx] + 0.5f < dist) continue
                                val rawW = if (hasPoly) (r * polyScaleLut[lutIdx] + 0.5f - dist) else (outerLimitF - dist)
                                if (rawW <= 0f) continue
                                var wf = if (rawW >= 1f) 1f else rawW
                                if (hasCatsEye) {
                                    val cdx = (nx - x).toFloat() + catsShiftXf
                                    val cDistSq = cdx * cdx + cdySq
                                    if (cDistSq >= outerLimitSqF) continue
                                    if (cDistSq > catInnerSqF) {
                                        val catW = outerLimitF - sqrt(cDistSq.toDouble()).toFloat()
                                        if (catW <= 0f) continue
                                        if (catW < 1f) wf *= catW
                                    }
                                }
                                if (radialLut != null) {
                                    val uIdx = (dist * invRadialScale + 0.5f).toInt().coerceIn(0, RADIAL_MOD_LUT_STEPS)
                                    wf *= radialLut[uIdx]
                                }
                                sumF += input[nIdx] * wf
                                sumWf += wf
                            }
                        }
                        output[centerIdx] = if (sumWf > 0f) (sumF / sumWf) else input[centerIdx]
                        continue
                    }

                    var sum = 0.0
                    var sumW = 0.0
                    for (ny in yMin..yMax) {
                        val dyInt = ny - y
                        val dy = dyInt.toDouble()
                        val dySq = dy * dy
                        val remSq = outerLimitSq - dySq
                        if (remSq < 0.0) continue
                        val maxDx = floor(sqrt(remSq)).toInt()
                        val xMin = max(0, x - maxDx)
                        val xMax = min(width - 1, x + maxDx)
                        val nRow = ny * width
                        val lutRow = if (useLut) (dyInt + DIST_LUT_RADIUS) * DIST_LUT_STRIDE + DIST_LUT_RADIUS - x else 0
                        for (nx in xMin..xMax) {
                            val nIdx = nRow + nx
                            val nDepth = depth[nIdx]
                            if (nDepth <= 0f) continue
                            val dx = (nx - x).toDouble()
                            val dist = if (useLut) distLut[lutRow + nx].toDouble() else sqrt(dx * dx + dySq)
                            if (nDepth < centerDepth && cocMap[nIdx] + 0.5 < dist) continue
                            val polyOverride = if (useLut && polyScaleLut != null) polyScaleLut[lutRow + nx].toDouble() else -1.0
                            val w = shapedBokehKernelWeight(
                                dx = dx,
                                dy = dy,
                                dist = dist,
                                r = rD,
                                polyStrength = polyStrength,
                                polyScaleOverride = polyOverride,
                                sector = sector,
                                halfSector = halfSector,
                                cosHalfSector = cosHalfSector,
                                catsShiftX = catsShiftX,
                                catsShiftY = catsShiftY,
                                hasCatsEye = hasCatsEye,
                                onionRing = onionRing,
                                rimHighlight = rimHighlight,
                                pupilMaskLut = pupilMaskLut,
                                cxNorm = cxNorm,
                                cyNorm = cyNorm,
                                fNumber = profile.fNumber,
                                lensHook = lensHook,
                            )
                            if (w <= 0.0) continue
                            sum += input[nIdx] * w
                            sumW += w
                        }
                    }
                    output[centerIdx] = if (sumW > 0.0) (sum / sumW).toFloat() else input[centerIdx]
                }
            }
        }
    }

    /**
     * Fused 3-channel longitudinal-CA shaped bokeh gather pass.
     *
     * Computes per-pixel normalized defocus `|d - s1| / d` once, scales analytically to R/G/B CoC
     * radii, and traverses the neighbor disk ONCE instead of 3 separate passes. When `|rR - rG|`
     * and `|rB - rG|` are sub-pixel (`< 0.02 px`, e.g. mild LoCA on standard GF lenses), shares
     * a single kernel weight across all 3 channels; when LoCA separation is larger, accumulates
     * exact per-channel R/G/B weights inside the single traversal.
     */
    private fun applyShapedDepthBokehLoCaFast(
        inR: FloatArray,
        inG: FloatArray,
        inB: FloatArray,
        depth: FloatArray,
        cocBase: FloatArray,
        width: Int,
        height: Int,
        profile: OpticalLensProfile,
        fR: Double,
        fG: Double,
        fB: Double,
        maxR: Float,
        polyScaleLut: FloatArray?,
        pupilMaskLut: FloatArray?,
        pupilRowMinLx: IntArray?,
        pupilRowMaxLx: IntArray?,
        outR: FloatArray,
        outG: FloatArray,
        outB: FloatArray,
    ) {
        val pixelCount = width * height
        val s1 = profile.focusDistanceM
        val pxPerMmRadius = (width.toDouble() / profile.sensorWidthMm) * 0.5
        fun scaleFor(focalMm: Double): Float {
            val fM = focalMm.coerceAtLeast(1e-3) * 0.001
            val denom = (s1 - fM).coerceAtLeast(1e-6)
            return (((fM * fM / profile.fNumber) * 1000.0 / denom) * pxPerMmRadius).toFloat()
        }
        val scaleRf = scaleFor(fR)
        val scaleGf = scaleFor(fG)
        val scaleBf = scaleFor(fB)
        val threads = effectiveThreads(pixelCount)

        OpticalParallelExecutor.parallelStripes(
            totalWork = pixelCount,
            threads = threads,
            minChunkSize = 4096,
        ) { start, end ->
            for (i in start until end) {
                val d = depth[i].toDouble()
                cocBase[i] = when {
                    d > 0.0 && d.isFinite() -> (abs(d - s1) / d).toFloat()
                    d == Double.POSITIVE_INFINITY -> 1.0f
                    else -> 0.0f
                }
            }
        }

        val halfW = (width - 1) * 0.5
        val halfH = (height - 1) * 0.5
        val invHalfDiag = 1.0 / max(hypot(halfW, halfH), 1.0)
        val catsEyeEff = profile.effectiveCatsEyeStrength()
        val hasAnyCatsEye = catsEyeEff > MIN_EFFECT_EPSILON
        val radialLut = buildRadialBokehModLut(profile.bokehRimHighlight, profile.bokehOnionRing)
        val distLut = DIST_LUT_FLOAT
        if (pupilMaskLut == null && NativeOpticsSimdBridge.isShapedBokehAvailable) {
            if (NativeOpticsSimdBridge.shapedBokehF32Mt(
                    inR = inR, inG = inG, inB = inB,
                    depth = depth, cocBase = cocBase,
                    distLut = distLut, distLutRadius = DIST_LUT_RADIUS,
                    polyScaleLut = polyScaleLut,
                    radialLut = radialLut, radialModSteps = RADIAL_MOD_LUT_STEPS,
                    width = width, height = height,
                    scaleR = scaleRf, scaleG = scaleGf, scaleB = scaleBf, maxR = maxR,
                    minBokehRadius = MIN_BOKEH_RADIUS_PX,
                    catsEyeEff = catsEyeEff.toFloat(),
                    isLoca = true,
                    outR = outR, outG = outG, outB = outB,
                    threads = nativeThreads(pixelCount),
                )
            ) {
                return
            }
        }
        val hasPoly = polyScaleLut != null
        val hasPupil = pupilMaskLut != null
        val hasRowSpans = hasPupil && pupilRowMinLx != null && pupilRowMaxLx != null

        OpticalParallelExecutor.parallelStripes(
            totalWork = height,
            threads = threads,
            minChunkSize = 8,
        ) { yStart, yEnd ->
            for (y in yStart until yEnd) {
                val rowOffset = y * width
                val cyNorm = (y - halfH) * invHalfDiag
                for (x in 0 until width) {
                    val centerIdx = rowOffset + x
                    val baseC = cocBase[centerIdx]
                    val rR = (baseC * scaleRf).coerceIn(0f, maxR)
                    val rG = (baseC * scaleGf).coerceIn(0f, maxR)
                    val rB = (baseC * scaleBf).coerceIn(0f, maxR)
                    val rMax = max(rR, max(rG, rB))
                    if (rMax < MIN_BOKEH_RADIUS_PX) {
                        outR[centerIdx] = inR[centerIdx]
                        outG[centerIdx] = inG[centerIdx]
                        outB[centerIdx] = inB[centerIdx]
                        continue
                    }

                    val centerDepth = depth[centerIdx]
                    var hasCatsEye = false
                    var catsDirX = 0f
                    var catsDirY = 0f
                    if (hasAnyCatsEye) {
                        val cxNorm = (x - halfW) * invHalfDiag
                        val rNorm = sqrt(cxNorm * cxNorm + cyNorm * cyNorm).coerceIn(0.0, 1.0)
                        if (rNorm > 0.05) {
                            hasCatsEye = true
                            val factor = (catsEyeEff * rNorm * 0.72).toFloat()
                            catsDirX = ((cxNorm / rNorm) * factor).toFloat()
                            catsDirY = ((cyNorm / rNorm) * factor).toFloat()
                        }
                    }

                    // Coalesced 3-channel path when R/G/B CoC difference is sub-pixel (< 0.02 px).
                    if (abs(rR - rG) < 0.02f && abs(rB - rG) < 0.02f) {
                        val r = rG
                        val radInt = ceil(r.toDouble()).toInt()
                        val yMin = max(0, y - radInt)
                        val yMax = min(height - 1, y + radInt)
                        val outerLimitF = r + 0.5f
                        val outerLimitSqF = outerLimitF * outerLimitF
                        val catInnerF = max(0f, r - 0.5f)
                        val catInnerSqF = catInnerF * catInnerF
                        val catsShiftXf = catsDirX * r
                        val catsShiftYf = catsDirY * r
                        val safeR = max(r, 1e-4f)
                        val invRadialScale = RADIAL_MOD_LUT_STEPS.toFloat() / safeR
                        val invPupilR = PUPIL_LUT_RADIUS.toFloat() / safeR
                        val rOverLut = safeR / PUPIL_LUT_RADIUS.toFloat()
                        var sumRf = 0f
                        var sumGf = 0f
                        var sumBf = 0f
                        var sumWf = 0f
                        for (ny in yMin..yMax) {
                            val dyInt = ny - y
                            var pLutRow = 0
                            var minLxRow = 0
                            var maxLxRow = PUPIL_LUT_STRIDE - 1
                            if (hasPupil) {
                                val ly = (PUPIL_LUT_RADIUS + 0.5f - dyInt * invPupilR).toInt()
                                if (ly !in 0 until PUPIL_LUT_STRIDE) continue
                                if (hasRowSpans) {
                                    minLxRow = pupilRowMinLx[ly]
                                    maxLxRow = pupilRowMaxLx[ly]
                                    if (minLxRow > maxLxRow) continue
                                }
                                pLutRow = ly * PUPIL_LUT_STRIDE
                            }
                            val dyFloat = dyInt.toFloat()
                            val remSqF = outerLimitSqF - dyFloat * dyFloat
                            if (remSqF < 0f) continue
                            val maxDx = floor(sqrt(remSqF.toDouble())).toInt()
                            var xMin = max(0, x - maxDx)
                            var xMax = min(width - 1, x + maxDx)
                            if (hasRowSpans) {
                                val spanMinDx = floor((PUPIL_LUT_RADIUS - maxLxRow - 1) * rOverLut).toInt()
                                val spanMaxDx = ceil((PUPIL_LUT_RADIUS - minLxRow + 1) * rOverLut).toInt()
                                if (x + spanMinDx > xMin) xMin = x + spanMinDx
                                if (x + spanMaxDx < xMax) xMax = x + spanMaxDx
                                if (xMin > xMax) continue
                            }
                            val nRow = ny * width
                            val lutRow = (dyInt + DIST_LUT_RADIUS) * DIST_LUT_STRIDE + DIST_LUT_RADIUS - x
                            val cdy = dyFloat + catsShiftYf
                            val cdySq = cdy * cdy
                            for (nx in xMin..xMax) {
                                var wf: Float
                                val dist: Float
                                val nIdx = nRow + nx
                                if (hasPupil) {
                                    val lx = (PUPIL_LUT_RADIUS + 0.5f - (nx - x) * invPupilR).toInt()
                                    if (lx !in minLxRow..maxLxRow) continue
                                    wf = pupilMaskLut[pLutRow + lx]
                                    if (wf <= 0f) continue
                                    val nDepth = depth[nIdx]
                                    if (nDepth <= 0f) continue
                                    dist = distLut[lutRow + nx]
                                    if (nDepth < centerDepth) {
                                        val nCoc = min(cocBase[nIdx] * scaleGf, maxR)
                                        if (nCoc + 0.5f < dist) continue
                                    }
                                } else {
                                    val nDepth = depth[nIdx]
                                    if (nDepth <= 0f) continue
                                    val lutIdx = lutRow + nx
                                    dist = distLut[lutIdx]
                                    if (nDepth < centerDepth) {
                                        val nCoc = min(cocBase[nIdx] * scaleGf, maxR)
                                        if (nCoc + 0.5f < dist) continue
                                    }
                                    val rawW = if (hasPoly) (r * polyScaleLut[lutIdx] + 0.5f - dist) else (outerLimitF - dist)
                                    if (rawW <= 0f) continue
                                    wf = if (rawW >= 1f) 1f else rawW
                                }
                                if (hasCatsEye) {
                                    val cdx = (nx - x).toFloat() + catsShiftXf
                                    val cDistSq = cdx * cdx + cdySq
                                    if (cDistSq >= outerLimitSqF) continue
                                    if (cDistSq > catInnerSqF) {
                                        val catW = outerLimitF - sqrt(cDistSq.toDouble()).toFloat()
                                        if (catW <= 0f) continue
                                        if (catW < 1f) wf *= catW
                                    }
                                }
                                if (radialLut != null) {
                                    val uIdx = (dist * invRadialScale + 0.5f).toInt().coerceIn(0, RADIAL_MOD_LUT_STEPS)
                                    wf *= radialLut[uIdx]
                                }
                                sumRf += inR[nIdx] * wf
                                sumGf += inG[nIdx] * wf
                                sumBf += inB[nIdx] * wf
                                sumWf += wf
                            }
                        }
                        if (sumWf > 0f) {
                            val invW = 1f / sumWf
                            outR[centerIdx] = sumRf * invW
                            outG[centerIdx] = sumGf * invW
                            outB[centerIdx] = sumBf * invW
                        } else {
                            outR[centerIdx] = inR[centerIdx]
                            outG[centerIdx] = inG[centerIdx]
                            outB[centerIdx] = inB[centerIdx]
                        }
                        continue
                    }

                    // Distinct per-channel LoCA path in one fused neighbor traversal.
                    val doR = rR >= MIN_BOKEH_RADIUS_PX
                    val doG = rG >= MIN_BOKEH_RADIUS_PX
                    val doB = rB >= MIN_BOKEH_RADIUS_PX
                    val radInt = ceil(rMax.toDouble()).toInt()
                    val yMin = max(0, y - radInt)
                    val yMax = min(height - 1, y + radInt)
                    val outerMaxF = rMax + 0.5f
                    val outerMaxSqF = outerMaxF * outerMaxF
                    val outerRF = rR + 0.5f; val outerRSqF = outerRF * outerRF; val innerRSqF = max(0f, rR - 0.5f).let { it * it }
                    val outerGF = rG + 0.5f; val outerGSqF = outerGF * outerGF; val innerGSqF = max(0f, rG - 0.5f).let { it * it }
                    val outerBF = rB + 0.5f; val outerBSqF = outerBF * outerBF; val innerBSqF = max(0f, rB - 0.5f).let { it * it }
                    val catsShiftRX = catsDirX * rR; val catsShiftRY = catsDirY * rR
                    val catsShiftGX = catsDirX * rG; val catsShiftGY = catsDirY * rG
                    val catsShiftBX = catsDirX * rB; val catsShiftBY = catsDirY * rB
                    val safeRR = max(rR, 1e-4f); val safeRG = max(rG, 1e-4f); val safeRB = max(rB, 1e-4f)
                    val invRadR = RADIAL_MOD_LUT_STEPS.toFloat() / safeRR
                    val invRadG = RADIAL_MOD_LUT_STEPS.toFloat() / safeRG
                    val invRadB = RADIAL_MOD_LUT_STEPS.toFloat() / safeRB
                    val invPupR = PUPIL_LUT_RADIUS.toFloat() / safeRR
                    val invPupG = PUPIL_LUT_RADIUS.toFloat() / safeRG
                    val invPupB = PUPIL_LUT_RADIUS.toFloat() / safeRB
                    var sumR = 0f; var sumWR = 0f
                    var sumG = 0f; var sumWG = 0f
                    var sumB = 0f; var sumWB = 0f

                    for (ny in yMin..yMax) {
                        val dyInt = ny - y
                        var pRowR = -1; var pRowG = -1; var pRowB = -1
                        if (hasPupil) {
                            if (doR) {
                                val ly = (PUPIL_LUT_RADIUS + 0.5f - dyInt * invPupR).toInt()
                                if (ly in 0 until PUPIL_LUT_STRIDE && (!hasRowSpans || pupilRowMinLx[ly] <= pupilRowMaxLx[ly])) pRowR = ly * PUPIL_LUT_STRIDE
                            }
                            if (doG) {
                                val ly = (PUPIL_LUT_RADIUS + 0.5f - dyInt * invPupG).toInt()
                                if (ly in 0 until PUPIL_LUT_STRIDE && (!hasRowSpans || pupilRowMinLx[ly] <= pupilRowMaxLx[ly])) pRowG = ly * PUPIL_LUT_STRIDE
                            }
                            if (doB) {
                                val ly = (PUPIL_LUT_RADIUS + 0.5f - dyInt * invPupB).toInt()
                                if (ly in 0 until PUPIL_LUT_STRIDE && (!hasRowSpans || pupilRowMinLx[ly] <= pupilRowMaxLx[ly])) pRowB = ly * PUPIL_LUT_STRIDE
                            }
                            if (pRowR < 0 && pRowG < 0 && pRowB < 0) continue
                        }
                        val dyFloat = dyInt.toFloat()
                        val remSqF = outerMaxSqF - dyFloat * dyFloat
                        if (remSqF < 0f) continue
                        val maxDx = floor(sqrt(remSqF.toDouble())).toInt()
                        val xMin = max(0, x - maxDx)
                        val xMax = min(width - 1, x + maxDx)
                        val nRow = ny * width
                        val lutRow = (dyInt + DIST_LUT_RADIUS) * DIST_LUT_STRIDE + DIST_LUT_RADIUS - x
                        val cdyRSq = (dyFloat + catsShiftRY).let { it * it }
                        val cdyGSq = (dyFloat + catsShiftGY).let { it * it }
                        val cdyBSq = (dyFloat + catsShiftBY).let { it * it }
                        for (nx in xMin..xMax) {
                            val nIdx = nRow + nx
                            val nDepth = depth[nIdx]
                            if (nDepth <= 0f) continue
                            val lutIdx = lutRow + nx
                            val dist = distLut[lutIdx]
                            val poly = if (hasPoly) polyScaleLut[lutIdx] else 1f
                            val isFg = nDepth < centerDepth
                            val nBase = if (isFg) cocBase[nIdx] else 0f
                            val dxInt = nx - x
                            val dxFloat = if (hasCatsEye) dxInt.toFloat() else 0f

                            if (doR && (!hasPupil || pRowR >= 0) && (!isFg || min(nBase * scaleRf, maxR) + 0.5f >= dist)) {
                                val wf0 = if (hasPupil) {
                                    val lx = (PUPIL_LUT_RADIUS + 0.5f - dxInt * invPupR).toInt()
                                    if (lx in 0 until PUPIL_LUT_STRIDE) pupilMaskLut[pRowR + lx] else 0f
                                } else {
                                    val rawW = if (hasPoly) (rR * poly + 0.5f - dist) else (outerRF - dist)
                                    if (rawW >= 1f) 1f else rawW
                                }
                                if (wf0 > 0f) {
                                    var wf = wf0
                                    var ok = true
                                    if (hasCatsEye) {
                                        val cdx = dxFloat + catsShiftRX
                                        val cSq = cdx * cdx + cdyRSq
                                        if (cSq >= outerRSqF) ok = false
                                        else if (cSq > innerRSqF) {
                                            val cw = outerRF - sqrt(cSq.toDouble()).toFloat()
                                            if (cw <= 0f) ok = false else if (cw < 1f) wf *= cw
                                        }
                                    }
                                    if (ok) {
                                        if (radialLut != null) wf *= radialLut[(dist * invRadR + 0.5f).toInt().coerceIn(0, RADIAL_MOD_LUT_STEPS)]
                                        sumR += inR[nIdx] * wf
                                        sumWR += wf
                                    }
                                }
                            }
                            if (doG && (!hasPupil || pRowG >= 0) && (!isFg || min(nBase * scaleGf, maxR) + 0.5f >= dist)) {
                                val wf0 = if (hasPupil) {
                                    val lx = (PUPIL_LUT_RADIUS + 0.5f - dxInt * invPupG).toInt()
                                    if (lx in 0 until PUPIL_LUT_STRIDE) pupilMaskLut[pRowG + lx] else 0f
                                } else {
                                    val rawW = if (hasPoly) (rG * poly + 0.5f - dist) else (outerGF - dist)
                                    if (rawW >= 1f) 1f else rawW
                                }
                                if (wf0 > 0f) {
                                    var wf = wf0
                                    var ok = true
                                    if (hasCatsEye) {
                                        val cdx = dxFloat + catsShiftGX
                                        val cSq = cdx * cdx + cdyGSq
                                        if (cSq >= outerGSqF) ok = false
                                        else if (cSq > innerGSqF) {
                                            val cw = outerGF - sqrt(cSq.toDouble()).toFloat()
                                            if (cw <= 0f) ok = false else if (cw < 1f) wf *= cw
                                        }
                                    }
                                    if (ok) {
                                        if (radialLut != null) wf *= radialLut[(dist * invRadG + 0.5f).toInt().coerceIn(0, RADIAL_MOD_LUT_STEPS)]
                                        sumG += inG[nIdx] * wf
                                        sumWG += wf
                                    }
                                }
                            }
                            if (doB && (!hasPupil || pRowB >= 0) && (!isFg || min(nBase * scaleBf, maxR) + 0.5f >= dist)) {
                                val wf0 = if (hasPupil) {
                                    val lx = (PUPIL_LUT_RADIUS + 0.5f - dxInt * invPupB).toInt()
                                    if (lx in 0 until PUPIL_LUT_STRIDE) pupilMaskLut[pRowB + lx] else 0f
                                } else {
                                    val rawW = if (hasPoly) (rB * poly + 0.5f - dist) else (outerBF - dist)
                                    if (rawW >= 1f) 1f else rawW
                                }
                                if (wf0 > 0f) {
                                    var wf = wf0
                                    var ok = true
                                    if (hasCatsEye) {
                                        val cdx = dxFloat + catsShiftBX
                                        val cSq = cdx * cdx + cdyBSq
                                        if (cSq >= outerBSqF) ok = false
                                        else if (cSq > innerBSqF) {
                                            val cw = outerBF - sqrt(cSq.toDouble()).toFloat()
                                            if (cw <= 0f) ok = false else if (cw < 1f) wf *= cw
                                        }
                                    }
                                    if (ok) {
                                        if (radialLut != null) wf *= radialLut[(dist * invRadB + 0.5f).toInt().coerceIn(0, RADIAL_MOD_LUT_STEPS)]
                                        sumB += inB[nIdx] * wf
                                        sumWB += wf
                                    }
                                }
                            }
                        }
                    }
                    outR[centerIdx] = if (doR && sumWR > 0f) (sumR / sumWR) else inR[centerIdx]
                    outG[centerIdx] = if (doG && sumWG > 0f) (sumG / sumWG) else inG[centerIdx]
                    outB[centerIdx] = if (doB && sumWB > 0f) (sumB / sumWB) else inB[centerIdx]
                }
            }
        }
    }

    private fun samplePlane(
        plane: FloatArray,
        width: Int,
        height: Int,
        sx: Double,
        sy: Double,
        useBicubic: Boolean,
        clampBorder: Boolean,
    ): Double {
        val maxX = (width - 1).toDouble()
        val maxY = (height - 1).toDouble()
        val x: Double
        val y: Double
        if (clampBorder) {
            x = sx.coerceIn(0.0, maxX)
            y = sy.coerceIn(0.0, maxY)
        } else {
            if (sx < -EDGE_EPSILON || sx > maxX + EDGE_EPSILON || sy < -EDGE_EPSILON || sy > maxY + EDGE_EPSILON) {
                return 0.0
            }
            x = sx.coerceIn(0.0, maxX)
            y = sy.coerceIn(0.0, maxY)
        }
        return if (useBicubic) {
            sampleBicubic(plane, width, height, x, y)
        } else {
            sampleBilinear(plane, width, height, x, y)
        }
    }

    private fun sampleBilinear(
        plane: FloatArray,
        width: Int,
        height: Int,
        x: Double,
        y: Double,
    ): Double {
        val x0 = floor(x).toInt().coerceIn(0, width - 1)
        val y0 = floor(y).toInt().coerceIn(0, height - 1)
        val x1 = min(x0 + 1, width - 1)
        val y1 = min(y0 + 1, height - 1)
        val fx = x - x0
        val fy = y - y0

        val row0 = y0 * width
        val row1 = y1 * width
        val c00 = plane[row0 + x0].toDouble()
        val c10 = plane[row0 + x1].toDouble()
        val c01 = plane[row1 + x0].toDouble()
        val c11 = plane[row1 + x1].toDouble()

        val top = c00 + (c10 - c00) * fx
        val bottom = c01 + (c11 - c01) * fx
        return top + (bottom - top) * fy
    }

    private fun sampleBicubic(
        plane: FloatArray,
        width: Int,
        height: Int,
        x: Double,
        y: Double,
    ): Double {
        val ix = floor(x).toInt()
        val iy = floor(y).toInt()
        val fx = x - ix
        val fy = y - iy

        val wx0 = catmullRomWeight(1.0 + fx)
        val wx1 = catmullRomWeight(fx)
        val wx2 = catmullRomWeight(1.0 - fx)
        val wx3 = catmullRomWeight(2.0 - fx)

        val wy0 = catmullRomWeight(1.0 + fy)
        val wy1 = catmullRomWeight(fy)
        val wy2 = catmullRomWeight(1.0 - fy)
        val wy3 = catmullRomWeight(2.0 - fy)

        val maxX = width - 1
        val maxY = height - 1
        val cx0 = (ix - 1).coerceIn(0, maxX)
        val cx1 = ix.coerceIn(0, maxX)
        val cx2 = (ix + 1).coerceIn(0, maxX)
        val cx3 = (ix + 2).coerceIn(0, maxX)

        val r0 = (iy - 1).coerceIn(0, maxY) * width
        val r1 = iy.coerceIn(0, maxY) * width
        val r2 = (iy + 1).coerceIn(0, maxY) * width
        val r3 = (iy + 2).coerceIn(0, maxY) * width

        val v0 = plane[r0 + cx0] * wx0 + plane[r0 + cx1] * wx1 + plane[r0 + cx2] * wx2 + plane[r0 + cx3] * wx3
        val v1 = plane[r1 + cx0] * wx0 + plane[r1 + cx1] * wx1 + plane[r1 + cx2] * wx2 + plane[r1 + cx3] * wx3
        val v2 = plane[r2 + cx0] * wx0 + plane[r2 + cx1] * wx1 + plane[r2 + cx2] * wx2 + plane[r2 + cx3] * wx3
        val v3 = plane[r3 + cx0] * wx0 + plane[r3 + cx1] * wx1 + plane[r3 + cx2] * wx2 + plane[r3 + cx3] * wx3

        return max(0.0, v0 * wy0 + v1 * wy1 + v2 * wy2 + v3 * wy3)
    }

    private fun sampleDepthNearest(
        depth: FloatArray,
        width: Int,
        height: Int,
        sx: Double,
        sy: Double,
        clampBorder: Boolean,
    ): Float {
        val maxX = (width - 1).toDouble()
        val maxY = (height - 1).toDouble()
        if (!clampBorder && (sx < -EDGE_EPSILON || sx > maxX + EDGE_EPSILON || sy < -EDGE_EPSILON || sy > maxY + EDGE_EPSILON)) {
            return 0f
        }
        val ix = floor(sx + 0.5).toInt().coerceIn(0, width - 1)
        val iy = floor(sy + 0.5).toInt().coerceIn(0, height - 1)
        return depth[iy * width + ix]
    }

    private fun catmullRomWeight(tRaw: Double): Double {
        val t = abs(tRaw)
        return when {
            t <= 1.0 -> (1.5 * t - 2.5) * t * t + 1.0
            t < 2.0 -> ((-0.5 * t + 2.5) * t - 4.0) * t + 2.0
            else -> 0.0
        }
    }

    companion object {
        const val DEFAULT_MAX_BOKEH_RADIUS_PX = 28
        private const val RADIAL_MOD_LUT_STEPS = 2048
        private const val PUPIL_LUT_RADIUS = 32
        private const val PUPIL_LUT_STRIDE = PUPIL_LUT_RADIUS * 2 + 1
        private const val PARALLEL_PIXEL_THRESHOLD = 16_384
        private const val DIST_LUT_RADIUS = 32
        private const val DIST_LUT_STRIDE = DIST_LUT_RADIUS * 2 + 1
        private const val DIST_LUT_SIZE = DIST_LUT_STRIDE * DIST_LUT_STRIDE
        private val DIST_LUT_FLOAT: FloatArray = FloatArray(DIST_LUT_SIZE) { i ->
            val dy = (i / DIST_LUT_STRIDE) - DIST_LUT_RADIUS
            val dx = (i % DIST_LUT_STRIDE) - DIST_LUT_RADIUS
            sqrt((dx * dx + dy * dy).toDouble()).toFloat()
        }
        private val ATAN2_LUT: DoubleArray = DoubleArray(DIST_LUT_SIZE) { i ->
            val dy = (i / DIST_LUT_STRIDE) - DIST_LUT_RADIUS
            val dx = (i % DIST_LUT_STRIDE) - DIST_LUT_RADIUS
            atan2(dy.toDouble(), dx.toDouble())
        }
        private const val MIN_RADIAL_FACTOR = 1e-4
        private const val MIN_BOKEH_RADIUS_PX = 0.5f
        private const val MIN_EFFECT_EPSILON = 1e-4
        private const val FLARE_HIGHLIGHT_THRESHOLD = 0.85f
        private const val EDGE_EPSILON = 1e-6
    }
}
