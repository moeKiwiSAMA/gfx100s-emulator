package com.github.nyabanban.fuji.emulator.components.powerpeer

import com.github.nyabanban.fuji.emulator.api.UartSerialPeer
import com.github.nyabanban.fuji.emulator.api.UartSerialPort
import org.junit.jupiter.api.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals

class RenesasRl78BootloaderPeerTest {
    private class LoopbackUartPort : UartSerialPort {
        val rx = ArrayDeque<Byte>()
        override fun attachPeer(peer: UartSerialPeer) = Unit
        override fun detachPeer(peer: UartSerialPeer) = Unit
        override fun pushRxBytes(bytes: ByteArray) {
            for (b in bytes) rx.addLast(b)
        }
        override fun rxPendingBytes(): Int = rx.size
        fun drain(): ByteArray {
            val out = ByteArray(rx.size)
            for (i in out.indices) out[i] = rx.removeFirst()
            return out
        }
    }

    private fun buildCmdFrame(cmd: Int, payload: ByteArray = ByteArray(0)): ByteArray {
        val len = 1 + payload.size
        val out = ByteArray(len + 4)
        out[0] = 0x01 // SOH
        out[1] = (len and 0xff).toByte()
        out[2] = (cmd and 0xff).toByte()
        System.arraycopy(payload, 0, out, 3, payload.size)
        out[2 + len] = RenesasRl78BootloaderPeer.computeChecksum(out, 1, 2 + len).toByte()
        out[3 + len] = 0x03 // ETX
        return out
    }

    private fun buildDataFrame(data: ByteArray, isLast: Boolean): ByteArray =
        RenesasRl78BootloaderPeer.buildFrame(data, if (isLast) 0x03 else 0x17)

    private fun send(peer: RenesasRl78BootloaderPeer, bytes: ByteArray) {
        for (b in bytes) peer.onHostTx(b)
    }

    private fun parseFrames(bytes: ByteArray): List<ByteArray> {
        val frames = mutableListOf<ByteArray>()
        var i = 0
        while (i < bytes.size) {
            assertEquals(0x02, bytes[i].toInt() and 0xff, "Expected STX at $i")
            val rawLen = bytes[i + 1].toInt() and 0xff
            val dataLen = if (rawLen == 0) 256 else rawLen
            val end = i + 2 + dataLen + 2
            val expectedSum = RenesasRl78BootloaderPeer.computeChecksum(bytes, i + 1, end - 2)
            assertEquals(expectedSum, bytes[end - 2].toInt() and 0xff, "Checksum mismatch")
            assertEquals(0x03, bytes[end - 1].toInt() and 0xff, "Expected ETX")
            frames += bytes.copyOfRange(i + 2, i + 2 + dataLen)
            i = end
        }
        return frames
    }

    @Test
    fun executesFullRl78SignatureEraseProgramAndVerifySequence() {
        val port = LoopbackUartPort()
        val peer = RenesasRl78BootloaderPeer(port, flashSizeBytes = 0xC000)

        // 1. Baud Rate Set (0x9A) -> 3-byte reply [0x06, 0x00, 0x00]
        send(peer, buildCmdFrame(0x9A, byteArrayOf(0x00, 0x21)))
        val baudReply = parseFrames(port.drain()).single()
        assertEquals(3, baudReply.size)
        assertEquals(0x06, baudReply[0].toInt() and 0xff)

        // 2. Reset (0x00) -> [0x06]
        send(peer, buildCmdFrame(0x00))
        assertContentEquals(byteArrayOf(0x06), parseFrames(port.drain()).single())

        // 3. Silicon Signature (0xC0) -> [0x06] + 22-byte signature with endAddr=0x00BFFF (48 KiB)
        send(peer, buildCmdFrame(0xC0))
        val sigFrames = parseFrames(port.drain())
        assertEquals(2, sigFrames.size)
        assertContentEquals(byteArrayOf(0x06), sigFrames[0])
        assertEquals(22, sigFrames[1].size)
        val endAddr = (sigFrames[1][13].toInt() and 0xff) or
            ((sigFrames[1][14].toInt() and 0xff) shl 8) or
            ((sigFrames[1][15].toInt() and 0xff) shl 16)
        assertEquals(0xC000, endAddr + 1)

        // 4. Blank Check (0x32) on initial zeroed block 0x0000..0x03FF -> 0x1B (not blank)
        val range0 = byteArrayOf(0x00, 0x00, 0x00, 0xFF.toByte(), 0x03, 0x00)
        send(peer, buildCmdFrame(0x32, range0 + byteArrayOf(0x00)))
        assertContentEquals(byteArrayOf(0x1B), parseFrames(port.drain()).single())

        // 5. Block Erase (0x22) -> 0x06, then Blank Check -> 0x06 (blank)
        send(peer, buildCmdFrame(0x22, byteArrayOf(0x00, 0x00, 0x00)))
        assertContentEquals(byteArrayOf(0x06), parseFrames(port.drain()).single())
        send(peer, buildCmdFrame(0x32, range0 + byteArrayOf(0x00)))
        assertContentEquals(byteArrayOf(0x06), parseFrames(port.drain()).single())

        // 6. Program 1 KiB (4 x 256B: 3 ETB + 1 ETX with trailing ACK frame)
        val imageBlock = ByteArray(1024) { ((it * 37) xor 0xA5).toByte() }
        send(peer, buildCmdFrame(0x40, range0))
        assertContentEquals(byteArrayOf(0x06), parseFrames(port.drain()).single())
        for (chunk in 0 until 4) {
            val slice = imageBlock.copyOfRange(chunk * 256, (chunk + 1) * 256)
            val isLast = (chunk == 3)
            send(peer, buildDataFrame(slice, isLast))
            val reply = parseFrames(port.drain())
            if (isLast) {
                assertEquals(2, reply.size)
                assertContentEquals(byteArrayOf(0x06, 0x06), reply[0])
                assertContentEquals(byteArrayOf(0x06), reply[1])
            } else {
                assertEquals(1, reply.size)
                assertContentEquals(byteArrayOf(0x06, 0x06), reply[0])
            }
        }
        assertContentEquals(imageBlock, peer.flashSnapshot().copyOfRange(0, 1024))

        // 7. Verify 1 KiB -> [0x06, 0x06] for every chunk, single frame even on ETX
        send(peer, buildCmdFrame(0x13, range0))
        assertContentEquals(byteArrayOf(0x06), parseFrames(port.drain()).single())
        for (chunk in 0 until 4) {
            val slice = imageBlock.copyOfRange(chunk * 256, (chunk + 1) * 256)
            send(peer, buildDataFrame(slice, isLast = (chunk == 3)))
            val reply = parseFrames(port.drain())
            assertEquals(1, reply.size)
            assertContentEquals(byteArrayOf(0x06, 0x06), reply[0])
        }

        // 8. Verify mismatch returns [0x06, 0x0F]
        send(peer, buildCmdFrame(0x13, range0))
        port.drain()
        val corrupted = imageBlock.copyOfRange(0, 256).also { it[0] = (it[0].toInt() xor 0xFF).toByte() }
        send(peer, buildDataFrame(corrupted, isLast = true))
        assertContentEquals(byteArrayOf(0x06, 0x0F), parseFrames(port.drain()).single())
    }
}
