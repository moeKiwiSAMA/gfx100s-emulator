package com.github.nyabanban.fuji.emulator.runtime

import com.github.nyabanban.fuji.emulator.api.ControlClient
import com.github.nyabanban.fuji.emulator.api.FlashFaultSpec
import com.github.nyabanban.fuji.emulator.api.FlashMode
import com.github.nyabanban.fuji.emulator.api.FlashProfile
import com.github.nyabanban.fuji.emulator.api.FlashProtocolMode
import com.github.nyabanban.fuji.emulator.api.FlashSyncMode
import org.junit.jupiter.api.Test
import java.net.URI
import java.net.http.HttpClient
import java.net.http.HttpRequest
import java.net.http.HttpResponse
import java.util.concurrent.CompletableFuture
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class HotShoeFlashControlServerTest {
    private class StubFlashControlClient(private val presentComponent: Boolean = true) : ControlClient {
        private var rev = 1L
        private var profile = FlashProfile.DETACHED.name
        private var mode = FlashMode.TTL.name
        private var syncMode = FlashSyncMode.FRONT_CURTAIN.name
        private var manualPowerRatio = 1.0
        private var fecEv = 0.0
        private var zoomMm = 50L
        private var autoFollowLensZoom = true
        private var guideNumberIso100At105mm = 50.0
        private var colorTempKelvin = 5600.0
        private var headPitchDeg = 0.0
        private var multiCount = 5L
        private var multiFrequencyHz = 10L
        private var recycleMultiplier = 1.0

        private var faultSeed = FlashFaultSpec.DEFAULT_SEED
        private var mainMisfireRate = 0.0
        private var preFlashMisfireRate = 0.0
        private var spiPacketDropRate = 0.0
        private var spiCrcErrorRate = 0.0
        private var uartPacketDropRate = 0.0
        private var uartChecksumErrorRate = 0.0
        private var readyStallRate = 0.0
        private var extraRecycleDelayMs = 0.0
        private var syncJitterUs = 0.0
        private var syncOffsetUs = 0.0
        private var contactBounceRate = 0.0

        private fun componentMap(): Map<String, Any?> {
            val attached = profile != FlashProfile.DETACHED.name
            val proto = when (profile) {
                FlashProfile.EF_X500_TTL_HSS.name, FlashProfile.EF_60_TTL_HSS.name -> FlashProtocolMode.MODERN_MODE2.name
                FlashProfile.EF_42_LEGACY.name -> FlashProtocolMode.LEGACY_MODE1.name
                else -> FlashProtocolMode.NONE.name
            }
            val cfg = linkedMapOf<String, Any?>(
                "profile" to profile,
                "mode" to mode,
                "syncMode" to syncMode,
                "manualPowerRatio" to manualPowerRatio,
                "fecEv" to fecEv,
                "zoomMm" to zoomMm,
                "autoFollowLensZoom" to autoFollowLensZoom,
                "guideNumberIso100At105mm" to guideNumberIso100At105mm,
                "colorTempKelvin" to colorTempKelvin,
                "headPitchDeg" to headPitchDeg,
                "multiCount" to multiCount,
                "multiFrequencyHz" to multiFrequencyHz,
                "recycleMultiplier" to recycleMultiplier,
                "faultSeed" to faultSeed,
                "mainMisfireRate" to mainMisfireRate,
                "preFlashMisfireRate" to preFlashMisfireRate,
                "spiPacketDropRate" to spiPacketDropRate,
                "spiCrcErrorRate" to spiCrcErrorRate,
                "uartPacketDropRate" to uartPacketDropRate,
                "uartChecksumErrorRate" to uartChecksumErrorRate,
                "readyStallRate" to readyStallRate,
                "extraRecycleDelayMs" to extraRecycleDelayMs,
                "syncJitterUs" to syncJitterUs,
                "syncOffsetUs" to syncOffsetUs,
                "contactBounceRate" to contactBounceRate,
            )
            val st = cfg + linkedMapOf(
                "attached" to attached,
                "uartReady" to attached,
                "protocolMode" to proto,
                "effectiveZoomMm" to zoomMm.toInt(),
                "effectiveGuideNumber" to if (attached) 42.0 else 0.0,
                "chargeState" to "FULL",
                "chargeFraction" to if (attached) 1.0 else 0.0,
                "capacitorVoltageV" to if (attached) 330.0 else 0.0,
                "maxVoltageV" to 330.0,
                "tubeTemperatureC" to 25.0,
                "thermalLockout" to false,
                "gpio12Pin4High" to (attached && profile != FlashProfile.MANUAL_XSYNC_ONLY.name),
                "gpio11Pin10Ready" to (attached && profile != FlashProfile.MANUAL_XSYNC_ONLY.name),
                "hssActive" to (syncMode == FlashSyncMode.HSS_FP.name),
                "preFlashesFired" to 0L,
                "mainFlashesFired" to 0L,
                "misfires" to 0L,
                "spiTransactions" to 0L,
                "spiCrcErrors" to 0L,
                "spiDrops" to 0L,
                "uartFramesReceived" to 0L,
                "uartChecksumErrors" to 0L,
                "uartDrops" to 0L,
                "contactBounces" to 0L,
                "syncOffsetAppliedUs" to syncOffsetUs,
                "lastEmission" to null,
            )
            return mapOf(
                "id" to "hotshoe-flash",
                "revision" to rev,
                "config" to cfg,
                "state" to st,
            )
        }

        override fun snapshot(): CompletableFuture<Map<String, Any?>> = CompletableFuture.completedFuture(
            mapOf("components" to if (presentComponent) listOf(componentMap()) else emptyList()),
        )

        var lastPatchedChanges: Map<String, Any> = emptyMap()
            private set

        override fun patch(id: String, revision: Long, changes: Map<String, Any>): CompletableFuture<Map<String, Any?>> {
            require(id == "hotshoe-flash" && revision == rev)
            lastPatchedChanges = LinkedHashMap(changes)
            changes["profile"]?.let { profile = it.toString() }
            changes["mode"]?.let { mode = it.toString() }
            changes["syncMode"]?.let { syncMode = it.toString() }
            changes["manualPowerRatio"]?.let { manualPowerRatio = (it as Number).toDouble() }
            changes["fecEv"]?.let { fecEv = (it as Number).toDouble() }
            changes["zoomMm"]?.let { zoomMm = (it as Number).toLong() }
            changes["autoFollowLensZoom"]?.let { autoFollowLensZoom = it as Boolean }
            changes["guideNumberIso100At105mm"]?.let { guideNumberIso100At105mm = (it as Number).toDouble() }
            changes["colorTempKelvin"]?.let { colorTempKelvin = (it as Number).toDouble() }
            changes["headPitchDeg"]?.let { headPitchDeg = (it as Number).toDouble() }
            changes["multiCount"]?.let { multiCount = (it as Number).toLong() }
            changes["multiFrequencyHz"]?.let { multiFrequencyHz = (it as Number).toLong() }
            changes["recycleMultiplier"]?.let { recycleMultiplier = (it as Number).toDouble() }
            changes["faultSeed"]?.let { faultSeed = (it as Number).toLong() }
            changes["mainMisfireRate"]?.let { mainMisfireRate = (it as Number).toDouble() }
            changes["preFlashMisfireRate"]?.let { preFlashMisfireRate = (it as Number).toDouble() }
            changes["spiPacketDropRate"]?.let { spiPacketDropRate = (it as Number).toDouble() }
            changes["spiCrcErrorRate"]?.let { spiCrcErrorRate = (it as Number).toDouble() }
            changes["uartPacketDropRate"]?.let { uartPacketDropRate = (it as Number).toDouble() }
            changes["uartChecksumErrorRate"]?.let { uartChecksumErrorRate = (it as Number).toDouble() }
            changes["readyStallRate"]?.let { readyStallRate = (it as Number).toDouble() }
            changes["extraRecycleDelayMs"]?.let { extraRecycleDelayMs = (it as Number).toDouble() }
            changes["syncJitterUs"]?.let { syncJitterUs = (it as Number).toDouble() }
            changes["syncOffsetUs"]?.let { syncOffsetUs = (it as Number).toDouble() }
            changes["contactBounceRate"]?.let { contactBounceRate = (it as Number).toDouble() }
            rev++
            return CompletableFuture.completedFuture(componentMap())
        }
    }

    private fun postJson(http: HttpClient, url: String, json: String): HttpResponse<String> = http.send(
        HttpRequest.newBuilder(URI.create(url))
            .header("Content-Type", "application/json")
            .POST(HttpRequest.BodyPublishers.ofString(json))
            .build(),
        HttpResponse.BodyHandlers.ofString(),
    )

    @Test
    fun controlFallbackRoutesReadConfigureInjectFaultsAndRejectInvalidInputs() {
        val http = HttpClient.newHttpClient()
        val stub = StubFlashControlClient(presentComponent = true)
        ControlServer(control = stub, port = 0).use { server ->
            val base = "http://127.0.0.1:${server.address.port}"

            // 1. GET /api/flash (falls back cleanly to hotshoe when flashStatus is null) and GET /api/hotshoe-flash
            val getFlash = http.send(HttpRequest.newBuilder(URI.create("$base/api/flash")).GET().build(), HttpResponse.BodyHandlers.ofString())
            assertEquals(200, getFlash.statusCode())
            assertEquals("DETACHED", Formats.json.readTree(getFlash.body()).path("profile").asText())

            val getHotshoe = http.send(HttpRequest.newBuilder(URI.create("$base/api/hotshoe-flash")).GET().build(), HttpResponse.BodyHandlers.ofString())
            assertEquals(200, getHotshoe.statusCode())
            val initial = Formats.json.readTree(getHotshoe.body())
            assertEquals("hotshoe-flash", initial.path("component").asText())
            assertEquals(false, initial.path("attached").asBoolean())

            // 2. POST /api/flash/config valid aliases & values
            val cfgResp = postJson(
                http,
                "$base/api/flash/config",
                """{"profile":"ef-x500","mode":"manual","sync":"hss","power":"1/4","fec":1.5,"zoom":85,"pitch":45.0,"multiCount":6,"multiFrequencyHz":20,"recycleMultiplier":0.5}""",
            )
            assertEquals(200, cfgResp.statusCode())
            val cfgJson = Formats.json.readTree(cfgResp.body())
            assertEquals("EF_X500_TTL_HSS", cfgJson.path("profile").asText())
            assertEquals(true, cfgJson.path("attached").asBoolean())
            assertEquals("MODERN_MODE2", cfgJson.path("protocolMode").asText())
            assertEquals("MANUAL", cfgJson.path("mode").asText())
            assertEquals("HSS_FP", cfgJson.path("syncMode").asText())
            assertEquals(0.25, cfgJson.path("manualPowerRatio").asDouble(), 1e-6)
            assertEquals(1.5, cfgJson.path("fecEv").asDouble(), 1e-6)
            assertEquals(85, cfgJson.path("zoomMm").asInt())
            assertEquals(false, cfgJson.path("autoFollowLensZoom").asBoolean())
            assertEquals(45.0, cfgJson.path("headPitchDeg").asDouble(), 1e-6)
            assertEquals(6, cfgJson.path("multiCount").asInt())
            assertEquals(20, cfgJson.path("multiFrequencyHz").asInt())
            assertEquals(0.5, stub.lastPatchedChanges["recycleMultiplier"] as Double, 1e-6)

            // zoom="auto" & detach=true
            val autoResp = postJson(http, "$base/api/flash/config", """{"zoom":"auto"}""")
            assertEquals(200, autoResp.statusCode())
            assertEquals(true, Formats.json.readTree(autoResp.body()).path("autoFollowLensZoom").asBoolean())

            val detachResp = postJson(http, "$base/api/flash/config", """{"detach":true}""")
            assertEquals(200, detachResp.statusCode())
            assertEquals("DETACHED", Formats.json.readTree(detachResp.body()).path("profile").asText())

            // 3. POST /api/flash/config 400 validation rejections
            for (bad in listOf(
                "{}",
                """{"unknownKey":1}""",
                """{"profile":null}""",
                """{"profile":"speedlite-999"}""",
                """{"mode":"INVALID"}""",
                """{"syncMode":"SIDEWAYS"}""",
                """{"manualPowerRatio":"1/1024"}""",
                """{"power":"1/0"}""",
                """{"fecEv":4.5}""",
                """{"zoomMm":12}""",
                """{"headPitchDeg":120.0}""",
                """{"multiCount":0}""",
                """{"multiFrequencyHz":250}""",
                """{"recycleMultiplier":25.0}""",
                """{"detach":"yes"}""",
            )) {
                val r = postJson(http, "$base/api/flash/config", bad)
                assertEquals(400, r.statusCode(), "Expected 400 for /api/flash/config body=$bad, got ${r.body()}")
            }
            val missingCt = http.send(
                HttpRequest.newBuilder(URI.create("$base/api/flash/config"))
                    .POST(HttpRequest.BodyPublishers.ofString("""{"profile":"ef-60"}"""))
                    .build(),
                HttpResponse.BodyHandlers.ofString(),
            )
            assertEquals(400, missingCt.statusCode())

            // 4. POST /api/flash/faults updates + reset
            val faultsResp = postJson(
                http,
                "$base/api/flash/faults",
                """{"seed":12345,"mainMisfireRate":0.5,"preFlashMisfireRate":0.25,"spiPacketDropRate":0.1,"spiCrcErrorRate":0.2,"uartPacketDropRate":0.05,"uartChecksumErrorRate":0.15,"readyStallRate":0.3,"extraRecycleDelayMs":250.0,"syncJitterUs":100.0,"syncOffsetUs":-1500.0,"contactBounceRate":0.05}""",
            )
            assertEquals(200, faultsResp.statusCode())
            val faultsJson = Formats.json.readTree(faultsResp.body()).path("faults")
            assertEquals(12345L, faultsJson.path("seed").asLong())
            assertEquals(0.5, faultsJson.path("mainMisfireRate").asDouble(), 1e-6)
            assertEquals(-1500.0, faultsJson.path("syncOffsetUs").asDouble(), 1e-6)

            val resetResp = postJson(http, "$base/api/flash/faults", """{"reset":true}""")
            assertEquals(200, resetResp.statusCode())
            val resetFaults = Formats.json.readTree(resetResp.body()).path("faults")
            assertEquals(FlashFaultSpec.DEFAULT_SEED, resetFaults.path("seed").asLong())
            assertEquals(0.0, resetFaults.path("mainMisfireRate").asDouble(), 1e-6)
            assertEquals(0.0, resetFaults.path("syncOffsetUs").asDouble(), 1e-6)

            // 5. POST /api/flash/faults 400 validation rejections
            for (bad in listOf(
                "{}",
                """{"reset":false}""",
                """{"unknownFault":0.5}""",
                """{"mainMisfireRate":1.5}""",
                """{"spiPacketDropRate":-0.1}""",
                """{"extraRecycleDelayMs":40000.0}""",
                """{"syncJitterUs":60000.0}""",
                """{"syncOffsetUs":-60000.0}""",
                """{"seed":1.5}""",
            )) {
                val r = postJson(http, "$base/api/flash/faults", bad)
                assertEquals(400, r.statusCode(), "Expected 400 for /api/flash/faults body=$bad, got ${r.body()}")
            }

            // 6. POST /api/flash/fire without handler returns 404 on valid input, 400 on invalid input
            assertEquals(404, postJson(http, "$base/api/flash/fire", "{}").statusCode())
            assertEquals(400, postJson(http, "$base/api/flash/fire", """{"preFlash":true,"isPreFlash":false}""").statusCode())
            assertEquals(400, postJson(http, "$base/api/flash/fire", """{"unknown":1}""").statusCode())
        }

        // Verify 404 when hotshoe-flash component is absent
        ControlServer(control = StubFlashControlClient(presentComponent = false), port = 0).use { server ->
            val base = "http://127.0.0.1:${server.address.port}"
            assertEquals(404, http.send(HttpRequest.newBuilder(URI.create("$base/api/flash")).GET().build(), HttpResponse.BodyHandlers.ofString()).statusCode())
            assertEquals(404, http.send(HttpRequest.newBuilder(URI.create("$base/api/hotshoe-flash")).GET().build(), HttpResponse.BodyHandlers.ofString()).statusCode())
            assertEquals(404, postJson(http, "$base/api/flash/config", """{"profile":"ef-x500"}""").statusCode())
            assertEquals(404, postJson(http, "$base/api/flash/faults", """{"reset":true}""").statusCode())
        }
    }

    @Test
    fun wiredHandlersMergeNorFlashAndSupportFireConfigAndFaultsEndToEnd() {
        val http = HttpClient.newHttpClient()
        var seq = 0L
        var forceRecharges = 0
        val currentState = linkedMapOf<String, Any?>(
            "ok" to true,
            "component" to "hotshoe-flash",
            "profile" to "EF_X500_TTL_HSS",
            "attached" to true,
            "mode" to "TTL",
            "syncMode" to "FRONT_CURTAIN",
            "chargeState" to "FULL",
            "chargeFraction" to 1.0,
            "faults" to mapOf("mainMisfireRate" to 0.0, "syncOffsetUs" to 0.0),
        )
        val fireCalls = mutableListOf<Pair<Boolean, Boolean>>()

        ControlServer(
            control = StubFlashControlClient(presentComponent = true),
            port = 0,
            flashStatus = { mapOf("unifiedNorMode" to true, "loaded" to true, "length" to 67108864L) },
            hotshoeFlashStatus = { LinkedHashMap(currentState) },
            hotshoeFlashConfig = { changes ->
                if (changes["forceRechargeFull"] == true) forceRecharges++
                currentState.putAll(changes.filterKeys { it != "forceRechargeFull" })
                LinkedHashMap(currentState)
            },
            hotshoeFlashFaults = { changes ->
                val mergedFaults = LinkedHashMap<String, Any?>().apply {
                    @Suppress("UNCHECKED_CAST")
                    putAll(currentState["faults"] as Map<String, Any?>)
                    putAll(changes)
                }
                currentState["faults"] = mergedFaults
                LinkedHashMap(currentState)
            },
            hotshoeFlashFire = { preFlash, rechargeFirst ->
                fireCalls += preFlash to rechargeFirst
                if (rechargeFirst) forceRecharges++
                val s = ++seq
                mapOf(
                    "ok" to true,
                    "emission" to mapOf(
                        "sequence" to s,
                        "kind" to if (preFlash) "PRE_FLASH" else "MAIN_FLASH",
                        "misfired" to false,
                        "energyJoules" to if (preFlash) 2.5 else 80.0,
                    ),
                    "telemetry" to LinkedHashMap(currentState),
                )
            },
        ).use { server ->
            val base = "http://127.0.0.1:${server.address.port}"

            // GET /api/flash merges NOR flash + hotshoeFlash
            val mergedResp = http.send(HttpRequest.newBuilder(URI.create("$base/api/flash")).GET().build(), HttpResponse.BodyHandlers.ofString())
            assertEquals(200, mergedResp.statusCode())
            val mergedTree = Formats.json.readTree(mergedResp.body())
            assertTrue(mergedTree.path("unifiedNorMode").asBoolean())
            assertEquals("EF_X500_TTL_HSS", mergedTree.path("hotshoeFlash").path("profile").asText())

            // POST /api/flash/config with forceRechargeFull=true
            val cfg = postJson(http, "$base/api/flash/config", """{"profile":"ef-60","forceRechargeFull":true}""")
            assertEquals(200, cfg.statusCode())
            assertEquals(1, forceRecharges)
            assertEquals("EF_60_TTL_HSS", Formats.json.readTree(cfg.body()).path("profile").asText())

            // POST /api/flash/faults
            val faults = postJson(http, "$base/api/flash/faults", """{"mainMisfireRate":0.4}""")
            assertEquals(200, faults.statusCode())
            assertEquals(0.4, Formats.json.readTree(faults.body()).path("faults").path("mainMisfireRate").asDouble(), 1e-6)

            // POST /api/flash/fire (empty body, {}, preFlash=true, isPreFlash=false+rechargeFirst=true)
            val fEmpty = http.send(
                HttpRequest.newBuilder(URI.create("$base/api/flash/fire")).POST(HttpRequest.BodyPublishers.noBody()).build(),
                HttpResponse.BodyHandlers.ofString(),
            )
            assertEquals(200, fEmpty.statusCode())
            assertEquals("MAIN_FLASH", Formats.json.readTree(fEmpty.body()).path("emission").path("kind").asText())

            val fBrace = postJson(http, "$base/api/flash/fire", "{}")
            assertEquals(200, fBrace.statusCode())

            val fPre = postJson(http, "$base/api/flash/fire", """{"preFlash":true}""")
            assertEquals(200, fPre.statusCode())
            assertEquals("PRE_FLASH", Formats.json.readTree(fPre.body()).path("emission").path("kind").asText())

            val fRech = postJson(http, "$base/api/flash/fire", """{"isPreFlash":false,"rechargeFirst":true}""")
            assertEquals(200, fRech.statusCode())
            assertEquals(2, forceRecharges)
            assertEquals(listOf(false to false, false to false, true to false, false to true), fireCalls)

            // 400 validation errors on /api/flash/fire
            for (bad in listOf(
                """{"preFlash":"true"}""",
                """{"rechargeFirst":"no"}""",
                """{"preFlash":true,"isPreFlash":true}""",
                """{"extra":123}""",
            )) {
                assertEquals(400, postJson(http, "$base/api/flash/fire", bad).statusCode(), "Expected 400 for body=$bad")
            }
        }
    }
}
