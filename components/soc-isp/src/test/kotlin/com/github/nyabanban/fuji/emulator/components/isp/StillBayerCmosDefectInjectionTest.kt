package com.github.nyabanban.fuji.emulator.components.isp

import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.api.Exposure
import com.github.nyabanban.fuji.emulator.api.SensorPort
import com.github.nyabanban.fuji.emulator.api.cmos.CmosDefectConfig
import com.github.nyabanban.fuji.emulator.api.cmos.CmosDefectModel
import com.github.nyabanban.fuji.emulator.api.cmos.CmosDefectPixel
import com.github.nyabanban.fuji.emulator.api.cmos.CmosDefectPort
import com.github.nyabanban.fuji.emulator.api.cmos.CmosDefectType
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Path
import kotlin.test.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class StillBayerCmosDefectInjectionTest {
    @Test
    fun renderStillBayerStripInjectsExactDefectsAcrossMultiStripReadoutAndIsNoOpWhenDisabled() {
        val width = 64
        val height = 48
        val stride = width * 2 + 16
        val base = 0x891995c0L
        val bits = 14
        val phases16 = intArrayOf(0x4000, 0x5000, 0x6000, 0x7000)

        val defectConfig = CmosDefectConfig(
            seed = 7L,
            sensorWidth = width,
            sensorHeight = height,
            bitDepth = 14,
            defects = listOf(
                CmosDefectPixel(2, 1, CmosDefectType.HOT, 15555),
                CmosDefectPixel(17, 19, CmosDefectType.DEAD, 12),
                CmosDefectPixel(33, 25, CmosDefectType.STUCK, 8192),
                CmosDefectPixel(62, 46, CmosDefectType.HOT, 16383),
            ),
        )
        val compiledModel = defectConfig.compile()
        var defectsEnabled = false

        val sensor = object : SensorPort, CmosDefectPort {
            override val cmosDefectEnabled: Boolean get() = defectsEnabled
            override val cmosDefectRevision: Long get() = if (defectsEnabled) 1L else 0L
            override fun activeDefectModel(): CmosDefectModel? = if (defectsEnabled) compiledModel else null
            override fun activeDefectConfig(): CmosDefectConfig? = defectConfig
            override fun activeDefectConfigPath(): String = ""
            override fun saveActiveDefectConfig(path: Path): Path = path

            override fun expose(exposure: Exposure, destination: ByteBuffer): Int {
                for (y in 0 until 576) {
                    for (x in 0 until 1024) {
                        destination.putShort(phases16[(y and 1) * 2 + (x and 1)].toShort())
                    }
                }
                return destination.position()
            }
        }

        fun runTwoStripReadout(engine: LiveViewDmaEngine): ByteArray {
            val data = ByteArray(stride * height) { 0x5A }
            val ram = object : DmaMemory {
                override fun check(address: Long, size: Long, write: Boolean) {
                    require(write && address >= base && address + size <= base + data.size)
                }
                override fun read(address: Long, destination: ByteBuffer) = error("Unexpected read")
                override fun write(address: Long, source: ByteBuffer) {
                    check(address, source.remaining().toLong(), true)
                    source.get(data, (address - base).toInt(), source.remaining())
                }
            }
            for ((first, count) in listOf(0 to 24, 24 to 24)) {
                assertTrue(
                    engine.renderStillBayerStrip(
                        tick = first.toLong(),
                        base = base,
                        width = width,
                        frameHeight = height,
                        firstRow = first,
                        rows = count,
                        stride = stride,
                        bits = bits,
                        sensor = sensor,
                        memory = ram,
                        lens = null,
                        exposure = LiveViewDmaEngine.DEFAULT_EXPOSURE_PARAMS,
                    ),
                )
            }
            return data
        }

        val engine = LiveViewDmaEngine()

        // 1. Disabled -> bit-exact clean Bayer frame
        defectsEnabled = false
        val cleanData = runTwoStripReadout(engine)
        val cleanDataRepeat = runTwoStripReadout(engine)
        assertContentEquals(cleanData, cleanDataRepeat)

        // 2. Enabled -> ONLY the 4 defective coordinates change; rowCache & neighboring rows untouched!
        defectsEnabled = true
        val defectedData = runTwoStripReadout(engine)
        val cleanView = ByteBuffer.wrap(cleanData).order(ByteOrder.LITTLE_ENDIAN)
        val defectedView = ByteBuffer.wrap(defectedData).order(ByteOrder.LITTLE_ENDIAN)
        val expectedMap = defectConfig.defects.associate { (it.x to it.y) to it.value }

        for (y in 0 until height) {
            for (x in 0 until width) {
                val off = y * stride + x * 2
                val cleanVal = cleanView.getShort(off).toInt() and 0xFFFF
                val gotVal = defectedView.getShort(off).toInt() and 0xFFFF
                val expectedDefect = expectedMap[x to y]
                if (expectedDefect != null) {
                    assertEquals(expectedDefect, gotVal, "Defect pixel ($x, $y) mismatch")
                } else {
                    assertEquals(cleanVal, gotVal, "Healthy pixel ($x, $y) must remain untouched (no rowCache bleed!)")
                }
            }
            for (pad in width * 2 until stride) {
                assertEquals(0x5A, defectedData[y * stride + pad].toInt(), "Stride padding must remain untouched")
            }
        }
    }
}
