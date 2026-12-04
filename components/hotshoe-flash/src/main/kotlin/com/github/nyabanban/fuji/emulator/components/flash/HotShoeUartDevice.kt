package com.github.nyabanban.fuji.emulator.components.flash

import com.github.nyabanban.fuji.emulator.api.UartSerialPeer

/**
 * Fujifilm GFX100S `UART0` (`0xFFF39000`, `1.5 Mbps`, GIC `254..257`) hot-shoe auxiliary controller.
 *
 * Implements FW 2.13 framing `[0x55, len, cmd, ...payload, (-sum) & 0xFF]`:
 * - `55 00 10 <csum>`: Shoe ready / presence poll -> replies `[55 01 10 <1|0> csum]`
 * - `55 00 20 <csum>`: Shoe mount & status poll -> replies `[55 01 20 <status> csum]`
 *   (bit 7 `0x80` = mounted & SPI active, bit 2 = `0` when ready)
 * - `55 00 30 <csum>`: Shoe line handshake check -> replies `[55 01 30 00 csum]`
 * - `55 01 11 <arg> <csum>`: Serial SPI3 mux enable (`01`), disable (`00`), or switch (`10`)
 * - `55 01 12 <mask> <csum>`: Bitmask `0..5` configuration
 * - `55 01 32 <arg> <csum>`: Extended shoe control command
 */
class HotShoeUartDevice(
    private val faultRng: DeterministicFaultRng,
    private val rxSink: (ByteArray) -> Unit,
    private val faultsProvider: () -> FlashFaultConfig,
    private val isMountedProvider: () -> Boolean,
) : UartSerialPeer {
    private enum class ParseState { WAIT_SYNC, READ_LEN, READ_CMD, READ_PAYLOAD, READ_CSUM }

    private var state = ParseState.WAIT_SYNC
    private var frameLen = 0
    private var frameCmd = 0
    private val payloadBuf = IntArray(256)
    private var payloadPos = 0
    private var runningSum = 0

    var muxEnabled: Boolean = false
        private set
    var shoeMask: Int = 0
        private set
    var lastControlArg: Int = 0
        private set
    var framesReceived: Long = 0L
        private set
    var txChecksumErrors: Long = 0L
        private set
    var injectedChecksumErrors: Long = 0L
        private set
    var injectedDrops: Long = 0L
        private set

    fun reset() {
        state = ParseState.WAIT_SYNC
        frameLen = 0
        frameCmd = 0
        payloadPos = 0
        runningSum = 0
        muxEnabled = false
        shoeMask = 0
        lastControlArg = 0
    }

    override fun onHostTx(byte: Byte) {
        val b = byte.toInt() and 0xFF
        when (state) {
            ParseState.WAIT_SYNC -> {
                if (b == SYNC_BYTE) {
                    state = ParseState.READ_LEN
                    runningSum = 0
                }
            }

            ParseState.READ_LEN -> {
                if (b <= MAX_PAYLOAD_LEN) {
                    frameLen = b
                    runningSum = (runningSum + b) and 0xFF
                    state = ParseState.READ_CMD
                } else {
                    state = if (b == SYNC_BYTE) ParseState.READ_LEN else ParseState.WAIT_SYNC
                    runningSum = 0
                }
            }

            ParseState.READ_CMD -> {
                frameCmd = b
                runningSum = (runningSum + b) and 0xFF
                payloadPos = 0
                state = if (frameLen == 0) ParseState.READ_CSUM else ParseState.READ_PAYLOAD
            }

            ParseState.READ_PAYLOAD -> {
                payloadBuf[payloadPos++] = b
                runningSum = (runningSum + b) and 0xFF
                if (payloadPos >= frameLen) {
                    state = ParseState.READ_CSUM
                }
            }

            ParseState.READ_CSUM -> {
                val expected = (-runningSum) and 0xFF
                state = ParseState.WAIT_SYNC
                if (b != expected) {
                    txChecksumErrors++
                    return
                }
                framesReceived++
                handleCommand(frameCmd, frameLen, payloadBuf)
            }
        }
    }

    private fun handleCommand(cmd: Int, len: Int, payload: IntArray) {
        val mounted = isMountedProvider()
        val replyPayload: IntArray = when (cmd) {
            CMD_READY_POLL -> {
                // FW 2.13 checks reply[len-2] == 1 for ready/attached
                intArrayOf(if (mounted) 0x01 else 0x00)
            }

            CMD_STATUS_POLL -> {
                // bit 7 (0x80): shoe mounted; bit 2 (0x04) == 0: shoe ready
                val status = if (mounted) 0x80 else 0x04
                intArrayOf(status)
            }

            CMD_HANDSHAKE_POLL -> intArrayOf(0x00)

            CMD_MUX_CTRL -> {
                val arg = if (len > 0) payload[0] else 0
                when (arg) {
                    0x01 -> muxEnabled = true
                    0x00 -> muxEnabled = false
                    0x10 -> muxEnabled = !muxEnabled
                }
                intArrayOf(0x00)
            }

            CMD_MASK_CFG -> {
                if (len > 0) {
                    shoeMask = payload[0] and 0x3F
                }
                intArrayOf(0x00)
            }

            CMD_EXT_CTRL -> {
                if (len > 0) {
                    lastControlArg = payload[0]
                }
                intArrayOf(0x00)
            }

            else -> return
        }

        val faults = faultsProvider()
        if (faultRng.roll(faults.uartPacketDropRate)) {
            injectedDrops++
            return
        }

        val corrupt = faultRng.roll(faults.uartChecksumErrorRate)
        if (corrupt) {
            injectedChecksumErrors++
        }
        rxSink(encodeFrame(cmd, replyPayload, corruptChecksum = corrupt))
    }

    fun saveSnapshot(): Map<String, Any?> = linkedMapOf(
        "muxEnabled" to muxEnabled,
        "shoeMask" to shoeMask,
        "lastControlArg" to lastControlArg,
        "framesReceived" to framesReceived,
        "txChecksumErrors" to txChecksumErrors,
        "injectedChecksumErrors" to injectedChecksumErrors,
        "injectedDrops" to injectedDrops,
    )

    fun restoreSnapshot(raw: Any?) {
        val map = raw as? Map<*, *> ?: throw IllegalArgumentException("Missing flash UART snapshot")
        reset()
        muxEnabled = map["muxEnabled"] as Boolean
        shoeMask = (map["shoeMask"] as Number).toInt()
        lastControlArg = (map["lastControlArg"] as Number).toInt()
        framesReceived = (map["framesReceived"] as Number).toLong()
        txChecksumErrors = (map["txChecksumErrors"] as Number).toLong()
        injectedChecksumErrors = (map["injectedChecksumErrors"] as Number).toLong()
        injectedDrops = (map["injectedDrops"] as Number).toLong()
    }

    companion object {
        const val SYNC_BYTE = 0x55
        const val MAX_PAYLOAD_LEN = 64

        const val CMD_READY_POLL = 0x10
        const val CMD_MUX_CTRL = 0x11
        const val CMD_MASK_CFG = 0x12
        const val CMD_STATUS_POLL = 0x20
        const val CMD_HANDSHAKE_POLL = 0x30
        const val CMD_EXT_CTRL = 0x32

        fun computeChecksum(len: Int, cmd: Int, payload: IntArray = intArrayOf()): Int {
            var sum = (len and 0xFF) + (cmd and 0xFF)
            for (b in payload) {
                sum += (b and 0xFF)
            }
            return (-sum) and 0xFF
        }

        fun encodeFrame(cmd: Int, payload: IntArray = intArrayOf(), corruptChecksum: Boolean = false): ByteArray {
            val len = payload.size
            val out = ByteArray(4 + len)
            out[0] = SYNC_BYTE.toByte()
            out[1] = (len and 0xFF).toByte()
            out[2] = (cmd and 0xFF).toByte()
            for (i in payload.indices) {
                out[3 + i] = (payload[i] and 0xFF).toByte()
            }
            val csum = computeChecksum(len, cmd, payload)
            out[3 + len] = ((if (corruptChecksum) (csum xor 0x01) else csum) and 0xFF).toByte()
            return out
        }
    }
}
