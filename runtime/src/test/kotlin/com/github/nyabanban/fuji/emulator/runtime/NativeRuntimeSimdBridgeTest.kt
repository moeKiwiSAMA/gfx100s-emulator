package com.github.nyabanban.fuji.emulator.runtime

import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.nio.file.Files
import java.nio.file.Path
import kotlin.test.assertEquals
import kotlin.test.assertNotNull
import kotlin.test.assertTrue

class NativeRuntimeSimdBridgeTest {
    @Test
    fun discoverLibraryPathFindsStagedRuntimeNativeLibraryFromHintDir(@TempDir tempHome: Path) {
        val isWindows = System.getProperty("os.name").orEmpty().lowercase().contains("win")
        val libName = if (isWindows) "fuji_isp_simd.dll" else "libfuji_isp_simd.so"
        val nativeDir = Files.createDirectories(tempHome.resolve("runtime/native"))
        val fakeLib = Files.writeString(nativeDir.resolve(libName), "placeholder")

        val prevProp = System.getProperty("fuji.isp.simd.library")
        try {
            System.clearProperty("fuji.isp.simd.library")
            val discovered = NativeRuntimeSimdBridge.discoverLibraryPath(hintDir = tempHome)
            assertNotNull(discovered, "Expected hintDir discovery to locate staged runtime/native/$libName")
            if (System.getenv("FUJI_ISP_SIMD_LIBRARY").isNullOrBlank()) {
                assertEquals(fakeLib.toAbsolutePath().normalize(), discovered.toAbsolutePath().normalize())
            }
        } finally {
            if (prevProp != null) System.setProperty("fuji.isp.simd.library", prevProp)
        }
    }

    @Test
    fun ensureLoadedWithRealLibraryHintSucceedsWhenAvailable(@TempDir tempHome: Path) {
        val isWindows = System.getProperty("os.name").orEmpty().lowercase().contains("win")
        val libName = if (isWindows) "fuji_isp_simd.dll" else "libfuji_isp_simd.so"
        val realLib = NativeRuntimeSimdBridge.discoverLibraryPath() ?: return

        val nativeDir = Files.createDirectories(tempHome.resolve("runtime/native"))
        Files.copy(realLib, nativeDir.resolve(libName))
        assertTrue(
            NativeRuntimeSimdBridge.ensureLoaded(tempHome),
            "NativeRuntimeSimdBridge.ensureLoaded(home) must load libfuji_isp_simd from hintDir/runtime/native",
        )
        assertTrue(NativeRuntimeSimdBridge.isAvailable)
        assertTrue(NativeRuntimeSimdBridge.isPackMovieTilesAvailable)
        assertTrue(NativeRuntimeSimdBridge.isScaleYyuv422Available)
    }
}
