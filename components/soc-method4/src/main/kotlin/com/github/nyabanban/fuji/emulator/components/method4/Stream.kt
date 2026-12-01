package com.github.nyabanban.fuji.emulator.components.method4

import java.util.Arrays

/** Bounded 2048-byte sliding history, cloned before each transaction. */
internal class Stream(var header: List<Int>?=null,var sourceBase: Long=0,var destination: Long=0,var consumed: Int=20,
    var produced: Int=0,var page: Int=0,var literal: Int=0,var matchFirst: Int?=null,private val history: ByteArray=ByteArray(2048)) {
    fun copy()=Stream(header,sourceBase,destination,consumed,produced,page,literal,matchFirst,history.copyOf())
    fun historyBytes(): ByteArray = history.copyOf()
    fun feed(input: ByteArray, inputLen: Int = input.size): ByteArray {
        val h=checkNotNull(header)
        val totalOutput=h[0]
        val totalPacked=h[1]
        require(inputLen<=totalPacked-consumed) { "method-4 input exceeds declared stream" }
        val remainingOut=totalOutput-produced
        val initialCap=if(remainingOut<=0) 0 else minOf(remainingOut,maxOf(inputLen*2,4096))
        var outBuf=ByteArray(initialCap)
        var outLen=0
        val hist=history
        var prod=produced
        var lit=literal
        var mf=matchFirst ?: -1
        var cons=consumed
        var i=0
        while(i<inputLen) {
            if(lit>0) {
                val chunk=minOf(lit,inputLen-i)
                require(prod+chunk<=totalOutput) { "LZ output exceeds declared size" }
                if(outLen+chunk>outBuf.size) {
                    val grow=minOf(totalOutput-produced,maxOf(outBuf.size*2,outLen+chunk+256))
                    outBuf=Arrays.copyOf(outBuf,grow)
                }
                System.arraycopy(input,i,outBuf,outLen,chunk)
                val hPos=prod and 2047
                val firstPart=minOf(chunk,2048-hPos)
                System.arraycopy(input,i,hist,hPos,firstPart)
                val rem=chunk-firstPart
                if(rem>0) {
                    System.arraycopy(input,i+firstPart,hist,0,rem)
                }
                outLen+=chunk
                prod+=chunk
                lit-=chunk
                i+=chunk
                cons+=chunk
                continue
            }
            val value=input[i].toInt() and 255
            i++
            cons++
            if(mf>=0) {
                val distance=((mf and 127) shl 4) or (value ushr 4)
                val count=value and 15
                require(distance in 1..prod && count>0) { "invalid LZ back reference" }
                require(prod+count<=totalOutput) { "LZ output exceeds declared size" }
                mf=-1
                if(outLen+count>outBuf.size) {
                    val grow=minOf(totalOutput-produced,maxOf(outBuf.size*2,outLen+count+256))
                    outBuf=Arrays.copyOf(outBuf,grow)
                }
                var k=0
                while(k<count) {
                    val b=hist[(prod-distance) and 2047]
                    hist[prod and 2047]=b
                    prod++
                    outBuf[outLen++]=b
                    k++
                }
            } else if(value==0) {
                error("zero LZ literal run")
            } else if(value<128) {
                lit=value
            } else {
                mf=value
            }
        }
        produced=prod
        literal=lit
        matchFirst=if(mf>=0) mf else null
        consumed=cons
        require(cons!=totalPacked || (lit==0 && mf<0 && prod==totalOutput)) { "truncated LZ token or decoded size mismatch" }
        return if(outLen==outBuf.size) outBuf else Arrays.copyOf(outBuf,outLen)
    }
}
