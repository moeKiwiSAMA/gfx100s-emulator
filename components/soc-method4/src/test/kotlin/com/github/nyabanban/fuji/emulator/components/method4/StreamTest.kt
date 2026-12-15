package com.github.nyabanban.fuji.emulator.components.method4

import org.junit.jupiter.api.Test
import kotlin.test.*

class StreamTest {
    @Test fun literalsAndOverlappingMatchTokensMayCrossSubmissions() {
        val literal=Stream(header=listOf(5,26,1,0x4000,4))
        assertContentEquals("ab".toByteArray(),literal.feed(byteArrayOf(5,97,98))); assertEquals(3,literal.literal)
        assertContentEquals("cde".toByteArray(),literal.feed("cde".toByteArray())); assertEquals(26,literal.consumed)
        val match=Stream(header=listOf(7,26,1,0x4000,4))
        assertContentEquals("abc".toByteArray(),match.feed(byteArrayOf(3,97,98,99,0x80.toByte())))
        val clone=match.copy()
        assertContentEquals("abca".toByteArray(),clone.feed(byteArrayOf(0x34))) // distance3 length4, overlapping
        assertEquals(3,match.produced); assertEquals(0x80,match.matchFirst); assertEquals(7,clone.produced)
    }
    @Test fun historyWrapAndMalformedTruncatedOrOverlongInputRefuse() {
        val size=2048; val input=ArrayList<Byte>(); val expected=ByteArray(size+15) { (it%251).toByte() }
        for(start in 0..<size step 127) { val count=minOf(127,size-start); input.add(count.toByte()); repeat(count) { input.add(expected[start+it]) } }
        input.add(0xff.toByte()); input.add(0xff.toByte()) // distance2047/length15 uses wrapped history
        repeat(15) { expected[size+it]=expected[size+it-2047] }
        val stream=Stream(header=listOf(expected.size,input.size+20,1,0x4000,4))
        assertContentEquals(expected,stream.feed(input.toByteArray()))
        listOf(byteArrayOf(0),byteArrayOf(0x80.toByte(),0x11),byteArrayOf(1,65,0x80.toByte(),0x10),byteArrayOf(1,65,0x80.toByte(),0x02),byteArrayOf(2,65),byteArrayOf(0x80.toByte())).forEach { bad ->
            assertFails { Stream(header=listOf(2,bad.size+20,1,0x4000,4)).feed(bad) }
        }
        assertFails { Stream(header=listOf(1,22,1,0x4000,4)).feed(byteArrayOf(2,65,66)) }
    }
    @Test fun feedIntoReusesScratchAndRemainsAtomicOnError() {
        val stream=Stream(header=listOf(8,29,1,0x4000,4))
        val scratch=ScratchOutput()
        stream.feedInto(byteArrayOf(3,65,66,67),4,scratch)
        assertEquals(3,scratch.length)
        assertContentEquals("ABC".toByteArray(),scratch.buffer.copyOfRange(scratch.offset,scratch.offset+scratch.length))
        val firstBuf=scratch.buffer
        val histBefore=stream.historyBytes()
        assertFails { stream.feedInto(byteArrayOf(0),1,scratch) }
        assertEquals(3,stream.produced)
        assertEquals(24,stream.consumed)
        assertContentEquals(histBefore,stream.historyBytes())
        stream.feedInto(byteArrayOf(0x80.toByte(),0x35),2,scratch) // distance 3, length 5 -> ABCAB
        assertSame(firstBuf,scratch.buffer)
        assertEquals(5,scratch.length)
        assertContentEquals("ABCAB".toByteArray(),scratch.buffer.copyOfRange(scratch.offset,scratch.offset+scratch.length))
        assertEquals(8,stream.produced)
    }

    @Test fun multiPageMixedLiteralsShortMatchesRleAndOverlapsDecodeAccuratelyAndReuseScratch() {
        val packed = ArrayList<Byte>()
        val expected = ArrayList<Byte>()
        // 1) 16-byte literal seed
        val seed = "0123456789ABCDEF".toByteArray()
        packed.add(seed.size.toByte())
        seed.forEach { packed.add(it); expected.add(it) }
        // 2) RLE distance=1, count=15 ('F' x 15)
        packed.add(0x80.toByte()); packed.add(0x1F.toByte())
        repeat(15) { expected.add('F'.code.toByte()) }
        // 3) Non-overlapping >=8 match (distance=20, count=12)
        val dist3 = 20; val cnt3 = 12
        packed.add((0x80 or (dist3 ushr 4)).toByte())
        packed.add((((dist3 and 0xF) shl 4) or cnt3).toByte())
        repeat(cnt3) { expected.add(expected[expected.size - dist3]) }
        // 4) Short non-overlapping match (distance=10, count=5)
        val dist4 = 10; val cnt4 = 5
        packed.add((0x80 or (dist4 ushr 4)).toByte())
        packed.add((((dist4 and 0xF) shl 4) or cnt4).toByte())
        repeat(cnt4) { expected.add(expected[expected.size - dist4]) }
        // 5) Overlapping match (distance=3, count=14)
        val dist5 = 3; val cnt5 = 14
        packed.add((0x80 or (dist5 ushr 4)).toByte())
        packed.add((((dist5 and 0xF) shl 4) or cnt5).toByte())
        repeat(cnt5) { expected.add(expected[expected.size - dist5]) }

        val packedArr = packed.toByteArray()
        val expectedArr = expected.toByteArray()
        // Feed in tiny 7-byte chunks to stress every literal & 2-byte match boundary split
        val stream = Stream(header = listOf(expectedArr.size, packedArr.size + 20, 1, 0x4000, 4))
        val decoded = ArrayList<Byte>()
        var off = 0
        while (off < packedArr.size) {
            val len = minOf(7, packedArr.size - off)
            val chunk = stream.feed(packedArr.copyOfRange(off, off + len))
            chunk.forEach { decoded.add(it) }
            off += len
        }
        assertContentEquals(expectedArr, decoded.toByteArray())
        assertEquals(expectedArr.size, stream.produced)
        assertEquals(packedArr.size + 20, stream.consumed)
    }
}
