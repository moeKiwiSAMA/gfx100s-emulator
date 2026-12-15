package com.github.nyabanban.fuji.emulator.components.dram

import com.github.nyabanban.fuji.emulator.api.*
import com.github.nyabanban.fuji.emulator.runtime.MmioRouter
import com.github.nyabanban.fuji.emulator.runtime.MmioWindow
import org.junit.jupiter.api.Test
import java.net.URLClassLoader
import java.nio.file.Files
import java.nio.file.Path
import java.util.ServiceLoader
import java.util.zip.ZipFile
import kotlin.test.*

class DramFactoryTest {
 private val f=DramFixture()
 private class Registry:Ports {
  val ports=linkedMapOf<String,Pair<String,Any>>()
  override fun<T:Any>register(owner:String,name:String,type:Class<T>,port:T){require(type.isInstance(port)&&name !in ports);ports[name]=owner to port}
  override fun<T:Any>find(name:String,type:Class<T>):T?=ports[name]?.second?.let{type.cast(it)}
  override fun removeOwner(owner:String){ports.entries.removeIf{it.value.first==owner}}
 }
 private class Context(var document:Map<String,Any?>):ComponentContext {
  override val directory=Path.of(DramTestPaths.value("studyOutput"),"component-data").toAbsolutePath().normalize()
  override val ports=Registry()
  var tick=0L;var loads=0;var eventsPublished=0
  override val clock=EmulationClock{tick}
  override val events=object:EventChannel {override fun publish(event:ComponentEvent){eventsPublished++};override fun subscribe(listener:(ComponentEvent)->Unit)=AutoCloseable{}}
  override fun dataPath(relative:String):Path=directory.resolve(relative).normalize().also{require(it.startsWith(directory)&&relative.isNotEmpty())}
  override fun readData(relative:String):Map<String,Any?> {dataPath(relative);require(relative=="input.yaml");loads++;return document}
 }
 private fun document(indices:List<Int> = listOf(1)):MutableMap<String,Any?> = linkedMapOf("schema" to 1,"profile" to DramFactory.PROFILE,"firmwareSha256" to DramFactory.FIRMWARE,"programmingWords" to f.programming.map{(o,v)->mapOf("offset" to o,"value" to v)},"configurationWords" to f.config.map{(o,v)->mapOf("offset" to o,"value" to v)},"banks" to indices.associate{it.toString() to linkedMapOf<String,Any?>("responseTicks" to listOf(20,20,20,20,20),"initialController7044" to 0x80,"initialController7364" to 0x40,"responses" to(0..4).associate{stage->stage.toString() to f.reply(stage).toList()}.toMutableMap())}.toMutableMap())
 private fun config()=mapOf<String,Any>("profile" to DramFactory.PROFILE,"inputFile" to "input.yaml")
 private fun create(c:Context,factory:ComponentFactory=DramFactory())=factory.create(c,config()).also{it.start()}
 private fun program(c:Context,index:Int){val p=c.ports.find("soc-dram.phy-$index",MmioDevice::class.java)!!;f.programming.forEach{(o,v)->p.write(o.toLong(),4,v)}}
 private fun control(c:Context,index:Int)=c.ports.find("soc-dram.controller-$index",MmioDevice::class.java)!!
 @Test fun defaultDisabledJarHasNoPortsInputsInterruptsOrSideEffects() {
  val factory=DramFactory();val c=Context(emptyMap());val defaults=factory.descriptor.settings.associate{it.key to it.default};val h=factory.create(c,defaults);h.start();assertEquals(false,h.state()["enabled"]);assertTrue(h.additionalMmioPorts().isEmpty());assertTrue(h.interruptRoutes().isEmpty());assertTrue(c.ports.ports.isEmpty());assertEquals(0,c.loads);assertEquals(0,c.eventsPublished);assertTrue(factory.descriptor.settings.all{!it.live});h.close()
 }
 @Test fun actualJarServiceLoaderKeepsApiParentLoadedAndHardwareClassesIsolated() {
  val jar=Path.of(DramTestPaths.value("candidateJar"));ZipFile(jar.toFile()).use{z->val names=z.entries().asSequence().map{it.name}.toList();assertFalse(names.any{it.startsWith("com/github/nyabanban/fuji/emulator/api/")});assertEquals(1,names.count{it=="META-INF/services/com.github.nyabanban.fuji.emulator.api.ComponentFactory"});val clazz=z.getInputStream(z.getEntry("com/github/nyabanban/fuji/emulator/components/dram/DramFactory.class")).readAllBytes();assertEquals(69,((clazz[6].toInt()and 255)shl 8)or(clazz[7].toInt()and 255))}
  val prefix="com.github.nyabanban.fuji.emulator.components.dram."
  val loader=object:URLClassLoader(arrayOf(jar.toUri().toURL()),ComponentFactory::class.java.classLoader) {
   override fun loadClass(name:String,resolve:Boolean):Class<*> = synchronized(getClassLoadingLock(name)) {if(name.startsWith(prefix)){val type=findLoadedClass(name)?:findClass(name);if(resolve)resolveClass(type);type}else super.loadClass(name,resolve)}
  }
  loader.use{val factories=ServiceLoader.load(ComponentFactory::class.java,it).toList();assertEquals(1,factories.size);val factory=factories.single();assertSame(it,factory.javaClass.classLoader);assertEquals("soc-dram",factory.descriptor.id);val c=Context(document());val h=create(c,factory);val p=control(c,1);assertSame(it,p.javaClass.classLoader);assertNotSame(it,MmioDevice::class.java.classLoader);program(c,1);p.write(0x7c18,4,0x40000000);c.tick=20;p.beforeInstruction(20);assertEquals(1L,p.read(0x7c18,4));val phy=c.ports.find("soc-dram.phy-1",MmioDevice::class.java)!!;assertEquals(0x30924L,phy.read(0x4670,4));h.close();assertFails{phy.read(0x4670,4)};assertFails{(p as ScheduledMmioDevice).nextDeadline()}}
 }
 @Test fun selectedBanksPublishOnlyTheirTwoPortsWithExplicitClockIndices() {
  val c=Context(document(listOf(3,0,1,2)));val h=create(c);assertEquals(8,h.additionalMmioPorts().size);assertEquals((0..3).map{"soc-dram.controller-$it"},h.additionalMmioPorts().filter{it.contains("controller")});for(i in 0..3){val p=control(c,i);assertEquals(9,p.clockOrder);assertEquals(i,p.clockIndex);assertTrue(p is ScheduledMmioDevice)};assertEquals(1,c.loads);h.close()
 }
 @Test fun exactPairHashChecksAndMalformedRootTypesRefuseBeforeAnyPublication() {
  val cases=mutableListOf<Map<String,Any?>>()
  for(key in document().keys)cases.add(document().also{it.remove(key)})
  cases.add(document().also{it["extra"]=0});cases.add(document().also{it["schema"]="1"});cases.add(document().also{it["schema"]=1.0});cases.add(document().also{it["firmwareSha256"]="other"});cases.add(document().also{it["profile"]="other"});cases.add(document().also{it["banks"]=emptyMap<String,Any>()});cases.add(document().also{it["banks"]=mapOf("4" to emptyMap<String,Any>())})
  cases.add(document().also{it["programmingWords"]=f.programming.dropLast(1).map{(o,v)->mapOf("offset" to o,"value" to v)}})
  cases.add(document().also{it["programmingWords"]=f.programming.mapIndexed{i,(o,v)->mapOf("offset" to o,"value" to if(i==0)v xor 1L else v)}})
  cases.add(document().also{it["configurationWords"]=f.config.mapIndexed{i,(o,v)->mapOf("offset" to if(i==0)0 else o,"value" to v)}})
  for(data in cases){val c=Context(data);assertFails{create(c)};assertTrue(c.ports.ports.isEmpty())}
 }
 @Suppress("UNCHECKED_CAST")
 @Test fun bankShapesLossyIntegersExtraBitsAndMissingPhasesRefuseBeforePublication() {
  for(case in 0..7){val data=document();val bank=((data["banks"]as MutableMap<String,Any?>)["1"]as MutableMap<String,Any?>);when(case){0->bank["responseTicks"]=listOf(0,1,1,1,1);1->bank["responseTicks"]=listOf(1.0,1,1,1,1);2->bank["initialController7044"]="0";3->bank["extra"]=1;4->bank["responses"]=mapOf("0" to f.reply(0).toList());5->(bank["responses"]as MutableMap<String,Any?>)["0"]=listOf(1,0x30000,0x30003,0x30004);6->(bank["responses"]as MutableMap<String,Any?>)["3"]=emptyList<Any>();7->bank.remove("initialController7364")};val c=Context(data);assertFails{create(c)};assertTrue(c.ports.ports.isEmpty())}
 }
 @Suppress("UNCHECKED_CAST")
 @Test fun inputSnapshotIsFrozenAndInvalidAccessesCannotOpenHoles() {
  val data=document();val c=Context(data);val h=create(c);val bank=(data["banks"]as MutableMap<String,Any?>)["1"]as MutableMap<String,Any?>;(bank["responses"]as MutableMap<String,Any?>)["0"]=null;c.document=emptyMap();program(c,1);val p=control(c,1);p.write(0x7c18,4,0x40000000);c.tick=20;p.beforeInstruction(20);assertEquals(1L,p.read(0x7c18,4));assertEquals(1,c.loads);val phy=c.ports.find("soc-dram.phy-1",MmioDevice::class.java)!!;for(offset in listOf(-4L,0L,0x2002L,0x10000L,0x100002000L))assertFails{phy.read(offset,4)};assertFails{phy.read(0x4670,1)};assertEquals(0,c.eventsPublished);h.close()
 }
 @Suppress("UNCHECKED_CAST")
 @Test fun nullSampleKeepsPendingAndRealRouterOrdersBanksBeforeDmaIndependentOfWindowOrder() {
  val data=document(listOf(3,1));val bank=(data["banks"]as MutableMap<String,Any?>)["1"]as MutableMap<String,Any?>;(bank["responses"]as MutableMap<String,Any?>)["0"]=null;val c=Context(data);val h=create(c);for(i in listOf(1,3)){program(c,i);control(c,i).write(0x7c18,4,0x40000000)}
  val before=h.state();val ctrl1=control(c,1);val ctrl3=control(c,3);var dma=false;val late=object:MmioDevice{override val clockOrder=10;override fun beforeInstruction(tick:Long){dma=true};override fun read(offset:Long,size:Int)=0L;override fun write(offset:Long,size:Int,value:Long){}}
  c.tick=20;for(reversed in listOf(false,true)){val windows=listOf(MmioWindow("bank3",0x10000,0x10000,ctrl3),MmioWindow("dma",0x40000,4,late),MmioWindow("bank1",0x20000,0x10000,ctrl1));val router=MmioRouter(if(reversed)windows.reversed()else windows);assertFails{router.beforeInstruction(20)};assertFalse(dma);assertEquals(before,h.state())}
  val earlier=object:MmioDevice{override val clockOrder=8;override fun beforeInstruction(tick:Long){error("temperature-first")};override fun read(offset:Long,size:Int)=0L;override fun write(offset:Long,size:Int,value:Long){}}
  assertTrue(assertFails{MmioRouter(listOf(MmioWindow("bank1",0x20000,0x10000,ctrl1),MmioWindow("early",0x50000,4,earlier))).beforeInstruction(20)}.message.orEmpty().contains("temperature-first"));assertEquals(before,h.state());h.close()
 }
 @Test fun disabledProfileCannotSelectInputAndDataPathEscapeRefusesBeforePublication() {
  val c=Context(document());assertFails{DramFactory().create(c,mapOf("profile" to "disabled","inputFile" to "input.yaml"))};assertFails{DramFactory().create(c,mapOf("profile" to DramFactory.PROFILE,"inputFile" to "../input.yaml"))};assertTrue(c.ports.ports.isEmpty())
 }

 @Test fun burstMemProfileExposesUmc1To3Phy1To3GatesPll6AndRoundTripsSnapshot() {
  val c = Context(emptyMap())
  val factory = DramFactory()
  val cfg = mapOf<String, Any>("profile" to DramFactory.BURSTMEM_PROFILE, "inputFile" to "")
  val comp = factory.create(c, cfg) as StatefulComponent
  comp.start()
  assertEquals(true, comp.state()["enabled"])
  assertEquals(DramFactory.BURSTMEM_ALL_PORTS, comp.additionalMmioPorts())

  // Verify UMC1..3 CS0/CS1 geometry and full SR-enter -> SR-exit -> DFI -> QoS handshakes (fuji-spx4-burstmem.c)
  val ckeRet = c.ports.find(DramFactory.BURSTMEM_CKE_RET_PORT, MmioDevice::class.java)!!
  for (ch in 1..3) {
   val umc = c.ports.find(DramFactory.burstMemUmcPort(ch), MmioDevice::class.java)!!
   val phy = c.ports.find(DramFactory.burstMemPhyPort(ch), MmioDevice::class.java)!!
   val ckeOff = ch * 0x10L
   assertEquals(DramFactory.UMC_CS0_VAL, umc.read(0x7200L, 4))
   assertEquals(DramFactory.UMC_CS1_VAL, umc.read(0x7210L, 4))
   assertTrue(phy.read(0x4660L, 4) != 0L)
   // SR-enter + CKE retention latch clears PHY ready/lock/post-SR health until warm SR-exit completes
   umc.write(0x7080L, 4, 0x100L)
   assertEquals(1L, umc.read(0x7090L, 4))
   assertEquals(0L, phy.read(0x2110L, 4))
   assertEquals(0L, phy.read(0x40DCL, 4))
   assertEquals(0L, phy.read(0x4670L, 4))
   ckeRet.write(ckeOff, 4, 1L)
   assertEquals(1L, ckeRet.read(ckeOff, 4))
   // Attempting PHY lock while CKE retention is still asserted must NOT lock PHY
   umc.write(0x7C18L, 4, 0x4000_0000L)
   assertEquals(0L, phy.read(0x4670L, 4))
   // Warm init + CKE release + PHY DLL/PLL locks
   umc.write(0x7040L, 4, 0x100L)
   assertEquals(0L, umc.read(0x7044L, 4))
   ckeRet.write(ckeOff, 4, 0L)
   assertEquals(0L, ckeRet.read(ckeOff, 4))
   umc.write(0x7C18L, 4, 0x4000_0000L)
   assertEquals(0x0003_0000L, phy.read(0x4670L, 4) and 0x0003_0000L)
   assertEquals(0x0003_0003L, phy.read(0x4674L, 4) and 0x0003_0003L)
   assertEquals(0x0003_0003L, phy.read(0x4678L, 4) and 0x0003_0003L)
   // SR-exit ack + SR exit + post-SR PHY health check
   umc.write(0x7C50L, 4, 1L)
   assertEquals(1L, umc.read(0x7C18L, 4) and 0x4000_0001L)
   umc.write(0x7080L, 4, 0x200L)
   assertEquals(0L, umc.read(0x7090L, 4) and 1L)
   assertEquals(1L, phy.read(0x2110L, 4) and 1L)
   assertEquals(0x0300L, phy.read(0x40DCL, 4) and 0x1300L)
   assertEquals(0x0300L, phy.read(0x42DCL, 4) and 0x1300L)
   assertEquals(0L, phy.read(0x40ECL, 4) and 0x0180L)
   assertEquals(0L, phy.read(0x42ECL, 4) and 0x0180L)
   assertEquals(0L, phy.read(0x40F8L, 4) and 0x00FF_0000L)
   assertEquals(0L, phy.read(0x42F8L, 4) and 0x00FF_0000L)
   // DFI init + W1C + AXI QoS commit auto-clear
   umc.write(0x7360L, 4, 0xFF00_C00DL)
   assertEquals(1L, umc.read(0x7364L, 4) and 1L)
   umc.write(0x7364L, 4, 1L)
   assertEquals(0L, umc.read(0x7364L, 4) and 1L)
   umc.write(0x5384L, 4, 1L)
   assertEquals(0L, umc.read(0x5384L, 4))
  }
  @Suppress("UNCHECKED_CAST")
  val bmCounters = comp.state()["burstMem"] as Map<String, Any?>
  assertEquals(listOf(1L, 1L, 1L), bmCounters["srEnterCount"])
  assertEquals(listOf(1L, 1L, 1L), bmCounters["srExitCount"])
  assertEquals(listOf(1L, 1L, 1L), bmCounters["qosCommitCount"])
  assertEquals(0x1_7000_0000L, DramHardwareGeometry.BURSTMEM_USABLE_CAPACITY_BYTES)

  // Verify 0xFF70F038 retention bits (0x40 / 0x800 / 0x10000), 0xFFF48334 reset gate, and PLL6 commit
  val pwr = c.ports.find(DramFactory.BURSTMEM_PWR_GATE_PORT, MmioDevice::class.java)!!
  val rst = c.ports.find(DramFactory.BURSTMEM_RST_GATE_PORT, MmioDevice::class.java)!!
  val pll6 = c.ports.find(DramFactory.BURSTMEM_PLL6_PORT, MmioDevice::class.java)!!
  assertEquals(DramFactory.PWR_GATE_ALL_ACTIVE, pwr.read(0L, 4))
  assertEquals(DramFactory.RST_GATE_ALL_ACTIVE, rst.read(0L, 4))
  // Park UMC1 preserving retention bit 0x40 (pwr_off = 0x3A0 cleared, keeping 0x40) -> 0 violations
  pwr.write(0L, 4, DramFactory.PWR_GATE_ALL_ACTIVE and 0x000003A0L.inv())
  @Suppress("UNCHECKED_CAST")
  val bmState1 = comp.state()["burstMem"] as Map<String, Any?>
  assertEquals(listOf(0L, 0L, 0L), bmState1["retentionViolations"])
  // Clearing UMC2 retention bit 0x800 increments violation counter
  pwr.write(0L, 4, DramFactory.PWR_GATE_ALL_ACTIVE and DramFactory.PWR_GATE_RET_UMC2.inv())
  @Suppress("UNCHECKED_CAST")
  val bmState2 = comp.state()["burstMem"] as Map<String, Any?>
  assertEquals(listOf(0L, 1L, 0L), bmState2["retentionViolations"])
  // PLL6 clk[38] write + commit (+0x80 = 2 -> polls back 0)
  pll6.write(0x44L, 4, 0x000L)
  pll6.write(0x80L, 4, 2L)
  assertEquals(0L, pll6.read(0x80L, 4))
  assertEquals(0L, pll6.read(0x44L, 4))

  // Snapshot round-trip & legacy BurstMem snapshot compatibility (without ckeRetWords/srExitCount/qosCommitCount)
  val snap = comp.saveSnapshot()
  val c2 = Context(emptyMap())
  val restored = factory.create(c2, cfg) as StatefulComponent
  restored.start()
  restored.restoreSnapshot(snap)
  assertEquals(comp.state(), restored.state())
  @Suppress("UNCHECKED_CAST")
  val legacySnap = snap.toMutableMap().apply {
   put("burstMem", (snap["burstMem"] as Map<String, Any?>).filterKeys {
    it !in setOf("ckeRetWords", "srExitCount", "qosCommitCount")
   })
  }
  val restoredLegacy = factory.create(Context(emptyMap()), cfg) as StatefulComponent
  restoredLegacy.start()
  restoredLegacy.restoreSnapshot(legacySnap)
  @Suppress("UNCHECKED_CAST")
  assertEquals(listOf(0L, 0L, 0L), (restoredLegacy.state()["burstMem"] as Map<String, Any?>)["srExitCount"])
  comp.close()
  restored.close()
  restoredLegacy.close()
 }
}
