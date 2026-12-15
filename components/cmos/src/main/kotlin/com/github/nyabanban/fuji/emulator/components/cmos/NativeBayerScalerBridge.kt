package com.github.nyabanban.fuji.emulator.components.cmos

import java.io.File
import java.lang.foreign.Arena
import java.lang.foreign.FunctionDescriptor
import java.lang.foreign.Linker
import java.lang.foreign.MemorySegment
import java.lang.foreign.SymbolLookup
import java.lang.foreign.ValueLayout
import java.lang.invoke.MethodHandle
import java.nio.ByteBuffer
import java.nio.file.Path

/**
 * Self-contained Panama FFM bridge for `fuji_isp_scale_bayer_u16_ev` in
 * `libfuji_isp_simd.so` / `fuji_isp_simd.dll`.
 *
 * Accelerates black-level-relative 16-bit Bayer EV scaling directly in a single
 * AVX-512 / AVX2 pass with zero 64 KB LUT rebuild. Transparently falls back to
 * pure JVM when the native library is absent or disabled (`-Dfuji.isp.simd=false`).
 */
internal object NativeBayerScalerBridge {
    private val libraryArena = Arena.global()
    private val loadLock = Any()

    @Volatile private var scaleBayerU16EvHandle: MethodHandle? = null
    @Volatile internal var forceDisabled: Boolean = false

    val isAvailable: Boolean
        get() = !forceDisabled && scaleBayerU16EvHandle != null

    init {
        ensureLoaded(null)
    }

    fun ensureLoaded(hintDir: Path? = null): Boolean {
        if (scaleBayerU16EvHandle != null) return !forceDisabled
        val disabledByEnv = System.getenv("FUJI_ISP_SIMD")?.equals("0", ignoreCase = true) == true ||
            System.getenv("FUJI_ISP_SIMD")?.equals("false", ignoreCase = true) == true
        val disabledByProp = System.getProperty("fuji.isp.simd")?.equals("false", ignoreCase = true) == true
        if (disabledByEnv || disabledByProp) return false
        synchronized(loadLock) {
            if (scaleBayerU16EvHandle != null) return !forceDisabled
            val candidate = discoverLibraryPath(hintDir) ?: return false
            return try {
                val lib = SymbolLookup.libraryLookup(candidate, libraryArena)
                val linker = Linker.nativeLinker()
                val hAbi = linker.downcallHandle(
                    lib.find("fuji_isp_simd_abi_version").orElseThrow(),
                    FunctionDescriptor.of(ValueLayout.JAVA_INT),
                )
                if ((hAbi.invokeExact() as Int) != 1) return false
                val sym = lib.find("fuji_isp_scale_bayer_u16_ev").orElse(null) ?: return false
                val hScale = linker.downcallHandle(
                    sym,
                    FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS,  // src
                        ValueLayout.ADDRESS,  // dst
                        ValueLayout.JAVA_INT, // sample_count
                        ValueLayout.JAVA_INT, // scale_q16
                        ValueLayout.JAVA_INT, // black
                        ValueLayout.JAVA_INT, // max_adu
                    ),
                    Linker.Option.critical(true),
                )
                scaleBayerU16EvHandle = hScale
                !forceDisabled
            } catch (_: Throwable) {
                false
            }
        }
    }

    fun scaleBayerU16Ev(
        src: ByteArray,
        dst: ByteArray,
        sampleCount: Int,
        scaleQ16: Int,
        black: Int,
        maxAdu: Int,
    ): Boolean {
        val h = scaleBayerU16EvHandle
        if (forceDisabled || h == null) return false
        return try {
            (
                h.invokeExact(
                    MemorySegment.ofArray(src),
                    MemorySegment.ofArray(dst),
                    sampleCount,
                    scaleQ16,
                    black,
                    maxAdu,
                ) as Int
                ) == 0
        } catch (_: Throwable) {
            false
        }
    }

    fun scaleBayerU16EvToBuffer(
        src: ByteArray,
        dst: ByteBuffer,
        sampleCount: Int,
        scaleQ16: Int,
        black: Int,
        maxAdu: Int,
    ): Boolean {
        val h = scaleBayerU16EvHandle
        if (forceDisabled || h == null) return false
        return try {
            val dstSeg = MemorySegment.ofBuffer(dst)
            (
                h.invokeExact(
                    MemorySegment.ofArray(src),
                    dstSeg,
                    sampleCount,
                    scaleQ16,
                    black,
                    maxAdu,
                ) as Int
                ) == 0
        } catch (_: Throwable) {
            false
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
        if (hintDir != null) addWalk(hintDir.toFile(), 6)
        System.getProperty("fuji.home")?.trim()?.takeIf { it.isNotEmpty() }?.let { home ->
            addWalk(File(home), 2)
        }
        runCatching {
            val loc = NativeBayerScalerBridge::class.java.protectionDomain?.codeSource?.location?.toURI()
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
}
