package com.github.nyabanban.fuji.emulator.components.method4

import java.util.Arrays

internal class ScratchOutput {
    var buffer: ByteArray = ByteArray(0)
    var offset: Int = 0
    var length: Int = 0
}

/** Bounded 2048-byte sliding history; atomic on decode error without cloning per page. */
internal class Stream(var header: List<Int>?=null,var sourceBase: Long=0,var destination: Long=0,var consumed: Int=20,
    var produced: Int=0,var page: Int=0,var literal: Int=0,var matchFirst: Int?=null,internal val history: ByteArray=ByteArray(2048)) {
    private var reusableScratch: ScratchOutput? = null
    fun copy()=Stream(header,sourceBase,destination,consumed,produced,page,literal,matchFirst,history.copyOf())
    fun historyBytes(): ByteArray = history.copyOf()
    fun feed(input: ByteArray, inputLen: Int = input.size): ByteArray {
        val scratch = reusableScratch ?: ScratchOutput().also { reusableScratch = it }
        feedInto(input, inputLen, scratch)
        val outLen = scratch.length
        if (outLen == 0) return ByteArray(0)
        return Arrays.copyOfRange(scratch.buffer, scratch.offset, scratch.offset + outLen)
    }

    /**
     * Decodes [input] (first [inputLen] bytes) into the reusable [out] buffer with a linearized
     * <=2048-byte history prefix so back-references (`distance <= 2047`) index contiguously with
     * zero ring-masking and zero heap allocation in steady state.
     *
     * Hot-path optimizations:
     * - Inline single-iteration literal runs (`System.arraycopy`) and 2-byte match decode (cuts loop iterations ~2x)
     * - Eliminates per-token `cons`/`prod` updates via `pos` + precomputed `maxPos` bound
     * - Unrolled short match copies + `System.arraycopy` for `distance >= count` + `Arrays.fill` for `distance == 1`
     *
     * Strictly atomic: neither [history] nor scalar stream cursors are mutated unless the entire
     * page validates cleanly.
     */
    fun feedInto(input: ByteArray, inputLen: Int, out: ScratchOutput) {
        val h=checkNotNull(header)
        val totalOutput=h[0]
        val totalPacked=h[1]
        val startCons=consumed
        require(inputLen<=totalPacked-startCons) { "method-4 input exceeds declared stream" }
        val startProd=produced
        val remainingOut=totalOutput-startProd
        val prefixLen=minOf(startProd,2048)
        val maxPos=prefixLen+remainingOut
        val minNeeded=prefixLen+if(remainingOut<=0) 0 else minOf(remainingOut,maxOf(inputLen*4,65536))
        var workBuf=out.buffer
        if(workBuf.size<minNeeded) {
            workBuf=ByteArray(minOf(maxPos,maxOf(minNeeded,workBuf.size*2)))
        }
        val hist=history
        if(prefixLen>0) {
            if(startProd<2048) {
                System.arraycopy(hist,0,workBuf,0,prefixLen)
            } else {
                val tailStart=startProd and 2047
                val first=2048-tailStart
                System.arraycopy(hist,tailStart,workBuf,0,first)
                if(tailStart>0) {
                    System.arraycopy(hist,0,workBuf,first,tailStart)
                }
            }
        }
        val prodBase=startProd-prefixLen
        var pos=prefixLen
        var lit=literal
        var mf=matchFirst ?: -1
        var i=0

        // Resume any pending literal run carried across page boundary
        if(lit>0 && i<inputLen) {
            val chunk=minOf(lit,inputLen)
            if(pos+chunk>maxPos) throw IllegalArgumentException("LZ output exceeds declared size")
            if(pos+chunk>workBuf.size) {
                val grow=minOf(maxPos,maxOf(workBuf.size*2,pos+chunk+4096))
                workBuf=Arrays.copyOf(workBuf,grow)
            }
            System.arraycopy(input,0,workBuf,pos,chunk)
            pos+=chunk
            lit-=chunk
            i=chunk
        }
        // Resume any pending 2-byte match token carried across page boundary
        if(mf>=0 && i<inputLen) {
            val value=input[i++].toInt() and 255
            val distance=((mf and 127) shl 4) or (value ushr 4)
            val count=value and 15
            if(distance<1 || distance>pos+prodBase || count<=0) throw IllegalArgumentException("invalid LZ back reference")
            if(pos+count>maxPos) throw IllegalArgumentException("LZ output exceeds declared size")
            mf=-1
            if(pos+count>workBuf.size) {
                val grow=minOf(maxPos,maxOf(workBuf.size*2,pos+count+4096))
                workBuf=Arrays.copyOf(workBuf,grow)
            }
            pos=copyMatch(workBuf,pos,distance,count)
        }

        // Steady-state token loop: handles full literal runs & 2-byte match tokens in a single iteration
        while(i<inputLen) {
            val tag=input[i++].toInt() and 255
            if(tag>=128) {
                if(i>=inputLen) {
                    mf=tag
                    break
                }
                val b2=input[i++].toInt() and 255
                val distance=((tag and 127) shl 4) or (b2 ushr 4)
                val count=b2 and 15
                if(distance<1 || distance>pos+prodBase || count<=0) throw IllegalArgumentException("invalid LZ back reference")
                if(pos+count>maxPos) throw IllegalArgumentException("LZ output exceeds declared size")
                if(pos+count>workBuf.size) {
                    val grow=minOf(maxPos,maxOf(workBuf.size*2,pos+count+4096))
                    workBuf=Arrays.copyOf(workBuf,grow)
                }
                pos=copyMatch(workBuf,pos,distance,count)
            } else if(tag>0) {
                val avail=inputLen-i
                val chunk=if(tag<=avail) tag else avail
                if(pos+chunk>maxPos) throw IllegalArgumentException("LZ output exceeds declared size")
                if(pos+chunk>workBuf.size) {
                    val grow=minOf(maxPos,maxOf(workBuf.size*2,pos+chunk+4096))
                    workBuf=Arrays.copyOf(workBuf,grow)
                }
                if(chunk>0) {
                    System.arraycopy(input,i,workBuf,pos,chunk)
                    pos+=chunk
                    i+=chunk
                }
                lit=tag-chunk
            } else {
                throw IllegalStateException("zero LZ literal run")
            }
        }
        val cons=startCons+i
        val prod=prodBase+pos
        require(cons!=totalPacked || (lit==0 && mf<0 && prod==totalOutput)) { "truncated LZ token or decoded size mismatch" }
        val outLen=pos-prefixLen
        val toCopy=minOf(outLen,2048)
        if(toCopy>0) {
            val hStart=(prod-toCopy) and 2047
            val first=minOf(toCopy,2048-hStart)
            System.arraycopy(workBuf,pos-toCopy,hist,hStart,first)
            val rem=toCopy-first
            if(rem>0) {
                System.arraycopy(workBuf,pos-toCopy+first,hist,0,rem)
            }
        }
        produced=prod
        literal=lit
        matchFirst=if(mf>=0) mf else null
        consumed=cons
        out.buffer=workBuf
        out.offset=prefixLen
        out.length=outLen
    }

    private fun copyMatch(workBuf: ByteArray, startPos: Int, distance: Int, count: Int): Int {
        var pos=startPos
        var src=pos-distance
        val end=pos+count
        if(distance>=count) {
            if(count>=8) {
                System.arraycopy(workBuf,src,workBuf,pos,count)
                return end
            }
            // Short non-overlapping copy (count 1..7)
            var p=pos
            var s=src
            while(p<end) {
                workBuf[p++]=workBuf[s++]
            }
            return end
        }
        if(distance==1) {
            val b=workBuf[src]
            if(count>=8) {
                Arrays.fill(workBuf,pos,end,b)
            } else {
                var p=pos
                while(p<end) workBuf[p++]=b
            }
            return end
        }
        // Overlapping copy (distance in 2..14, count <= 15)
        while(pos<end) {
            workBuf[pos++]=workBuf[src++]
        }
        return end
    }
}
