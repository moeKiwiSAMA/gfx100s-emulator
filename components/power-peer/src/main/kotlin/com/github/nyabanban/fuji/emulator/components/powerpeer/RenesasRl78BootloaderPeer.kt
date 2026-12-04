package com.github.nyabanban.fuji.emulator.components.powerpeer

import com.github.nyabanban.fuji.emulator.api.UartSerialPeer
import com.github.nyabanban.fuji.emulator.api.UartSerialPort

/**
 * Standard Renesas RL78 2-wire UART serial programming bootloader peer attached to
 * `soc-uart.uart0.serial` (`0xFFF39000`, `GIC IRQ 254`).
 *
 * Implements the hardware RL78 serial programming protocol (`section4.bin 0x0120AF94..0x0120DEAC`):
 * - `SOH (0x01)` command frames: `0x9A` (Baud Rate Set), `0x00` (Reset), `0xC0` (Silicon Signature
 *   reporting 48 KiB code flash `0x000000..0x00BFFF`), `0x32` (Blank Check), `0x22` (1 KiB Block
 *   Erase), `0x40` (Programming), `0x13` (Verify).
 * - `STX (0x02)` data frames with `ETB (0x17)` continuation / `ETX (0x03)` termination and 8-bit
 *   two's-complement checksums (`SUM = (0 - sum(LEN..DATA)) & 0xFF`).
 */
internal class RenesasRl78BootloaderPeer(
    private val port: UartSerialPort,
    flashSizeBytes: Int = DEFAULT_FLASH_SIZE_BYTES,
) : UartSerialPeer {
    private val flashMem = ByteArray(flashSizeBytes)
    private val rxBuf = ByteArray(MAX_FRAME_BYTES)
    private var rxPos = 0
    private var expectedLen = 0
    private var activeDataCmd = 0
    private var dataCursor = 0
    private var dataEnd = 0
    private var commandCount = 0L
    private var programBytes = 0L
    private var verifyBytes = 0L

    override fun onHostTx(byte: Byte) {
        val b = byte.toInt() and 0xff
        if (rxPos == 0) {
            if (b == SOH || (b == STX && (activeDataCmd == CMD_PROGRAMMING || activeDataCmd == CMD_VERIFY))) {
                rxBuf[0] = byte
                rxPos = 1
                expectedLen = 0
            }
            return
        }
        if (rxPos == 1) {
            val header = rxBuf[0].toInt() and 0xff
            if (header == SOH && b !in 1..15) {
                resetRx()
                return
            }
            rxBuf[1] = byte
            rxPos = 2
            val dataLen = if (b == 0) 256 else b
            expectedLen = 2 + dataLen + 2 // header(2) + data + checksum(1) + ETX/ETB(1)
            return
        }
        if (rxPos < rxBuf.size) {
            rxBuf[rxPos++] = byte
        } else {
            resetRx()
            return
        }
        if (expectedLen > 0 && rxPos >= expectedLen) {
            val frameLen = expectedLen
            resetRx()
            handleFrame(frameLen)
        }
    }

    override fun onLineConfigChanged(ibrd: Int, fbrd: Int, lcrH: Long, uartCr: Long) {
        if ((uartCr and 1L) == 0L) {
            resetRx()
        }
    }

    private fun resetRx() {
        rxPos = 0
        expectedLen = 0
    }

    private fun handleFrame(frameLen: Int) {
        val header = rxBuf[0].toInt() and 0xff
        val endByte = rxBuf[frameLen - 1].toInt() and 0xff
        val validEnd = (header == SOH && endByte == ETX) ||
            (header == STX && (endByte == ETX || endByte == ETB))
        if (!validEnd) {
            port.pushRxBytes(buildFrame(byteArrayOf(STATUS_PACKET_ERR)))
            return
        }
        val expectedSum = computeChecksum(rxBuf, 1, frameLen - 2)
        val actualSum = rxBuf[frameLen - 2].toInt() and 0xff
        if (expectedSum != actualSum) {
            port.pushRxBytes(buildFrame(byteArrayOf(STATUS_CHECKSUM_ERR)))
            return
        }
        if (header == SOH) {
            handleCommand(frameLen)
        } else {
            handleDataFrame(frameLen, isLast = (endByte == ETX))
        }
    }

    private fun handleCommand(frameLen: Int) {
        commandCount++
        val cmd = rxBuf[2].toInt() and 0xff
        val payloadOffset = 3
        val payloadLen = frameLen - 5
        when (cmd) {
            CMD_RESET -> {
                activeDataCmd = 0
                port.pushRxBytes(buildFrame(byteArrayOf(STATUS_ACK)))
            }
            CMD_BAUD_SET -> {
                activeDataCmd = 0
                // section4 0x0120D8C8 expects a 3-byte reply with byte[0] == 0x06
                port.pushRxBytes(buildFrame(byteArrayOf(STATUS_ACK, 0x00, 0x00)))
            }
            CMD_SILICON_SIGNATURE -> {
                activeDataCmd = 0
                val sig = buildSiliconSignature(flashMem.size)
                val ackFrame = buildFrame(byteArrayOf(STATUS_ACK))
                val sigFrame = buildFrame(sig)
                port.pushRxBytes(ackFrame + sigFrame)
            }
            CMD_BLANK_CHECK -> {
                activeDataCmd = 0
                if (payloadLen < 6) {
                    port.pushRxBytes(buildFrame(byteArrayOf(STATUS_PARAM_ERR)))
                    return
                }
                val start = readLe24(rxBuf, payloadOffset)
                val end = readLe24(rxBuf, payloadOffset + 3)
                var isBlank = start <= end && end < flashMem.size
                if (isBlank) {
                    var i = start
                    while (i <= end) {
                        if ((flashMem[i].toInt() and 0xff) != 0xff) {
                            isBlank = false
                            break
                        }
                        i++
                    }
                }
                port.pushRxBytes(buildFrame(byteArrayOf(if (isBlank) STATUS_ACK else STATUS_NOT_BLANK)))
            }
            CMD_BLOCK_ERASE -> {
                activeDataCmd = 0
                if (payloadLen < 3) {
                    port.pushRxBytes(buildFrame(byteArrayOf(STATUS_PARAM_ERR)))
                    return
                }
                val blockAddr = readLe24(rxBuf, payloadOffset)
                val end = minOf(blockAddr + ERASE_BLOCK_BYTES, flashMem.size)
                if (blockAddr in 0 until end) {
                    flashMem.fill(0xff.toByte(), blockAddr, end)
                }
                port.pushRxBytes(buildFrame(byteArrayOf(STATUS_ACK)))
            }
            CMD_PROGRAMMING -> {
                if (payloadLen < 6) {
                    port.pushRxBytes(buildFrame(byteArrayOf(STATUS_PARAM_ERR)))
                    return
                }
                activeDataCmd = CMD_PROGRAMMING
                dataCursor = readLe24(rxBuf, payloadOffset)
                dataEnd = readLe24(rxBuf, payloadOffset + 3)
                port.pushRxBytes(buildFrame(byteArrayOf(STATUS_ACK)))
            }
            CMD_VERIFY -> {
                if (payloadLen < 6) {
                    port.pushRxBytes(buildFrame(byteArrayOf(STATUS_PARAM_ERR)))
                    return
                }
                activeDataCmd = CMD_VERIFY
                dataCursor = readLe24(rxBuf, payloadOffset)
                dataEnd = readLe24(rxBuf, payloadOffset + 3)
                port.pushRxBytes(buildFrame(byteArrayOf(STATUS_ACK)))
            }
            else -> {
                activeDataCmd = 0
                port.pushRxBytes(buildFrame(byteArrayOf(STATUS_CMD_ERR)))
            }
        }
    }

    private fun handleDataFrame(frameLen: Int, isLast: Boolean) {
        val dataLen = frameLen - 4
        when (activeDataCmd) {
            CMD_PROGRAMMING -> {
                for (i in 0 until dataLen) {
                    val dst = dataCursor + i
                    if (dst in flashMem.indices) {
                        flashMem[dst] = rxBuf[2 + i]
                    }
                }
                dataCursor += dataLen
                programBytes += dataLen
                val stFrame = buildFrame(byteArrayOf(STATUS_ACK, STATUS_ACK))
                if (isLast) {
                    activeDataCmd = 0
                    // section4 0x0120B634 (r7=1): final ETX expects status frame + trailing 1-byte ACK frame
                    port.pushRxBytes(stFrame + buildFrame(byteArrayOf(STATUS_ACK)))
                } else {
                    port.pushRxBytes(stFrame)
                }
            }
            CMD_VERIFY -> {
                var allMatch = true
                for (i in 0 until dataLen) {
                    val dst = dataCursor + i
                    if (dst !in flashMem.indices || flashMem[dst] != rxBuf[2 + i]) {
                        allMatch = false
                        break
                    }
                }
                dataCursor += dataLen
                verifyBytes += dataLen
                if (isLast) activeDataCmd = 0
                val st2 = if (allMatch) STATUS_ACK else STATUS_VERIFY_ERR
                port.pushRxBytes(buildFrame(byteArrayOf(STATUS_ACK, st2)))
            }
            else -> {
                port.pushRxBytes(buildFrame(byteArrayOf(STATUS_CMD_ERR)))
            }
        }
    }

    fun flashSnapshot(): ByteArray = flashMem.copyOf()

    fun stats(): Map<String, Long> = mapOf(
        "commands" to commandCount,
        "programBytes" to programBytes,
        "verifyBytes" to verifyBytes,
    )

    companion object {
        const val DEFAULT_FLASH_SIZE_BYTES = 0xC000 // 48 KiB (matches GXUP0004.DAT power sub-MCU image)
        private const val ERASE_BLOCK_BYTES = 0x400 // 1 KiB RL78 erase block
        private const val MAX_FRAME_BYTES = 264
        private const val SOH = 0x01
        private const val STX = 0x02
        private const val ETX = 0x03
        private const val ETB = 0x17

        private const val CMD_RESET = 0x00
        private const val CMD_VERIFY = 0x13
        private const val CMD_BLOCK_ERASE = 0x22
        private const val CMD_BLANK_CHECK = 0x32
        private const val CMD_PROGRAMMING = 0x40
        private const val CMD_BAUD_SET = 0x9A
        private const val CMD_SILICON_SIGNATURE = 0xC0

        private const val STATUS_CMD_ERR: Byte = 0x04
        private const val STATUS_PARAM_ERR: Byte = 0x05
        private const val STATUS_ACK: Byte = 0x06
        private const val STATUS_CHECKSUM_ERR: Byte = 0x07
        private const val STATUS_VERIFY_ERR: Byte = 0x0F
        private const val STATUS_PACKET_ERR: Byte = 0x10
        private const val STATUS_NOT_BLANK: Byte = 0x1B

        private fun readLe24(buf: ByteArray, offset: Int): Int =
            (buf[offset].toInt() and 0xff) or
                ((buf[offset + 1].toInt() and 0xff) shl 8) or
                ((buf[offset + 2].toInt() and 0xff) shl 16)

        internal fun computeChecksum(buf: ByteArray, fromInclusive: Int, toExclusive: Int): Int {
            var sum = 0
            for (i in fromInclusive until toExclusive) {
                sum = (sum - (buf[i].toInt() and 0xff)) and 0xff
            }
            return sum
        }

        internal fun buildFrame(data: ByteArray, endByte: Int = ETX): ByteArray {
            val lenByte = data.size and 0xff
            val out = ByteArray(data.size + 4)
            out[0] = STX.toByte()
            out[1] = lenByte.toByte()
            System.arraycopy(data, 0, out, 2, data.size)
            out[2 + data.size] = computeChecksum(out, 1, 2 + data.size).toByte()
            out[3 + data.size] = endByte.toByte()
            return out
        }

        internal fun buildSiliconSignature(flashSizeBytes: Int): ByteArray {
            val sig = ByteArray(22)
            // Standard Renesas RL78/G13 48 KiB silicon signature layout (22 bytes)
            sig[0] = 0x10
            sig[1] = 0x00
            sig[2] = 0x06
            val name = "R5F100GD  ".toByteArray(Charsets.US_ASCII)
            System.arraycopy(name, 0, sig, 3, name.size)
            val endAddr = (flashSizeBytes - 1).coerceAtLeast(0)
            sig[13] = (endAddr and 0xff).toByte()
            sig[14] = ((endAddr ushr 8) and 0xff).toByte()
            sig[15] = ((endAddr ushr 16) and 0xff).toByte()
            sig[16] = 0xff.toByte()
            sig[17] = 0x0f
            sig[18] = 0x0f
            sig[19] = 0x01
            sig[20] = 0x00
            sig[21] = 0x00
            return sig
        }
    }
}
