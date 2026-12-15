package com.github.nyabanban.fuji.emulator.api.cmos

import java.nio.charset.StandardCharsets
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.StandardCopyOption
import java.util.Locale

/**
 * Zero-dependency, versioned JSON persistence codec for [CmosDefectConfig].
 *
 * Writes compact, human-readable UTF-8 JSON (LF line endings, no BOM, trailing single LF)
 * using tuple encoding `[x, y, "HOT"|"DEAD"|"STUCK", value]` for defect entries. On load,
 * accepts both compact tuple entries and object entries `{"x":..,"y":..,"type":..,"value":..}`
 * while strictly validating schema version, bounds, types, and file size.
 */
object CmosDefectConfigCodec {
    /** Maximum config file size accepted on load (32 MiB). */
    const val MAX_CONFIG_FILE_BYTES: Long = 32L * 1024L * 1024L

    private val ALLOWED_TOP_KEYS = setOf(
        "version",
        "enabled",
        "seed",
        "sensorWidth",
        "sensorHeight",
        "bitDepth",
        "obOffsetX",
        "obOffsetY",
        "avoidPdaf",
        "darkTempScale",
        "isoGainScale",
        "defects",
    )

    /** Atomically writes [config] as versioned UTF-8 JSON to [path]. */
    @JvmStatic
    fun save(path: Path, config: CmosDefectConfig) {
        val target = path.toAbsolutePath().normalize()
        val parent = target.parent
        if (parent != null) {
            Files.createDirectories(parent)
        }
        val payload = encodeToString(config).toByteArray(StandardCharsets.UTF_8)
        val tmp = Files.createTempFile(parent ?: Path.of("."), ".cmos-defects-", ".tmp")
        try {
            Files.write(tmp, payload)
            try {
                Files.move(tmp, target, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING)
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(tmp, target, StandardCopyOption.REPLACE_EXISTING)
            }
        } catch (t: Throwable) {
            runCatching { Files.deleteIfExists(tmp) }
            throw t
        }
    }

    /** Loads and strictly validates a [CmosDefectConfig] JSON file from [path]. */
    @JvmStatic
    fun load(path: Path): CmosDefectConfig {
        val target = path.toAbsolutePath().normalize()
        require(Files.exists(target)) { "CMOS defect config file does not exist: $target" }
        require(Files.isRegularFile(target)) { "CMOS defect config path is not a regular file: $target" }
        val fileSize = Files.size(target)
        require(fileSize in 1L..MAX_CONFIG_FILE_BYTES) {
            "CMOS defect config file size $fileSize out of bounds (1..$MAX_CONFIG_FILE_BYTES): $target"
        }
        val raw = Files.readString(target, StandardCharsets.UTF_8)
        return decodeFromString(raw)
    }

    /** Serializes [config] into canonical UTF-8 JSON (LF, single trailing LF). */
    @JvmStatic
    fun encodeToString(config: CmosDefectConfig): String {
        val sb = StringBuilder(256 + config.defects.size * 24)
        sb.append("{\n")
        sb.append("  \"version\": ").append(config.version).append(",\n")
        sb.append("  \"enabled\": ").append(config.enabled).append(",\n")
        sb.append("  \"seed\": ").append(config.seed).append(",\n")
        sb.append("  \"sensorWidth\": ").append(config.sensorWidth).append(",\n")
        sb.append("  \"sensorHeight\": ").append(config.sensorHeight).append(",\n")
        sb.append("  \"bitDepth\": ").append(config.bitDepth).append(",\n")
        sb.append("  \"obOffsetX\": ").append(config.obOffsetX).append(",\n")
        sb.append("  \"obOffsetY\": ").append(config.obOffsetY).append(",\n")
        sb.append("  \"avoidPdaf\": ").append(config.avoidPdaf).append(",\n")
        sb.append("  \"darkTempScale\": ").append(formatDouble(config.darkTempScale)).append(",\n")
        sb.append("  \"isoGainScale\": ").append(formatDouble(config.isoGainScale)).append(",\n")
        if (config.defects.isEmpty()) {
            sb.append("  \"defects\": []\n")
        } else {
            sb.append("  \"defects\": [\n")
            val lastIdx = config.defects.lastIndex
            for (i in 0..lastIdx) {
                val d = config.defects[i]
                sb.append("    [")
                    .append(d.x).append(", ")
                    .append(d.y).append(", \"")
                    .append(d.type.name).append("\", ")
                    .append(d.value).append(']')
                if (i < lastIdx) sb.append(',')
                sb.append('\n')
            }
            sb.append("  ]\n")
        }
        sb.append("}\n")
        return sb.toString()
    }

    /** Parses and strictly validates [json] into a [CmosDefectConfig]. */
    @JvmStatic
    fun decodeFromString(json: String): CmosDefectConfig {
        require(json.isNotBlank()) { "CMOS defect config JSON is empty" }
        val parser = StrictJsonParser(json)
        val root = parser.parseRootObject()
        parser.expectEof()

        var version: Int? = null
        var enabled = true
        var seed = 0L
        var sensorWidth: Int? = null
        var sensorHeight: Int? = null
        var bitDepth = CmosDefectConfig.DEFAULT_BIT_DEPTH
        var obOffsetX = 0
        var obOffsetY = 0
        var avoidPdaf = true
        var darkTempScale = 1.0
        var isoGainScale = 0.0
        var defects: List<CmosDefectPixel>? = null

        for ((key, value) in root) {
            require(key in ALLOWED_TOP_KEYS) { "Unknown field '$key' in CMOS defect config" }
            when (key) {
                "version" -> version = requireExactInt(value, "version")
                "enabled" -> enabled = requireBoolean(value, "enabled")
                "seed" -> seed = requireExactLong(value, "seed")
                "sensorWidth" -> sensorWidth = requireExactInt(value, "sensorWidth")
                "sensorHeight" -> sensorHeight = requireExactInt(value, "sensorHeight")
                "bitDepth" -> bitDepth = requireExactInt(value, "bitDepth")
                "obOffsetX" -> obOffsetX = requireExactInt(value, "obOffsetX")
                "obOffsetY" -> obOffsetY = requireExactInt(value, "obOffsetY")
                "avoidPdaf" -> avoidPdaf = requireBoolean(value, "avoidPdaf")
                "darkTempScale" -> darkTempScale = requireFiniteDouble(value, "darkTempScale")
                "isoGainScale" -> isoGainScale = requireFiniteDouble(value, "isoGainScale")
                "defects" -> defects = parseDefectList(value)
            }
        }

        val resolvedVersion = version ?: throw IllegalArgumentException("Missing required field 'version'")
        val resolvedWidth = sensorWidth ?: throw IllegalArgumentException("Missing required field 'sensorWidth'")
        val resolvedHeight = sensorHeight ?: throw IllegalArgumentException("Missing required field 'sensorHeight'")
        val resolvedDefects = defects ?: throw IllegalArgumentException("Missing required field 'defects'")

        return CmosDefectConfig(
            version = resolvedVersion,
            enabled = enabled,
            seed = seed,
            sensorWidth = resolvedWidth,
            sensorHeight = resolvedHeight,
            bitDepth = bitDepth,
            obOffsetX = obOffsetX,
            obOffsetY = obOffsetY,
            avoidPdaf = avoidPdaf,
            darkTempScale = darkTempScale,
            isoGainScale = isoGainScale,
            defects = resolvedDefects,
        )
    }

    private fun parseDefectList(raw: Any?): List<CmosDefectPixel> {
        val arr = raw as? List<*> ?: throw IllegalArgumentException("Field 'defects' must be a JSON array")
        require(arr.size <= CmosDefectConfig.MAX_DEFECT_COUNT) {
            "Defect count ${arr.size} exceeds maximum ${CmosDefectConfig.MAX_DEFECT_COUNT}"
        }
        val out = ArrayList<CmosDefectPixel>(arr.size)
        for (i in arr.indices) {
            val entry = arr[i]
            when (entry) {
                is List<*> -> {
                    require(entry.size == 4) {
                        "Defect entry #$i tuple must have exactly 4 elements [x, y, type, value], got ${entry.size}"
                    }
                    val x = requireExactInt(entry[0], "defects[$i][0] (x)")
                    val y = requireExactInt(entry[1], "defects[$i][1] (y)")
                    val typeRaw = entry[2] as? String
                        ?: throw IllegalArgumentException("defects[$i][2] (type) must be a string")
                    val value = requireExactInt(entry[3], "defects[$i][3] (value)")
                    out.add(CmosDefectPixel(x, y, CmosDefectType.parse(typeRaw), value))
                }
                is Map<*, *> -> {
                    @Suppress("UNCHECKED_CAST")
                    val obj = entry as Map<String, Any?>
                    val allowed = setOf("x", "y", "type", "value")
                    for (k in obj.keys) {
                        require(k in allowed) { "Unknown key '$k' in defects[$i]" }
                    }
                    val x = requireExactInt(obj["x"], "defects[$i].x")
                    val y = requireExactInt(obj["y"], "defects[$i].y")
                    val typeRaw = obj["type"] as? String
                        ?: throw IllegalArgumentException("defects[$i].type must be a string")
                    val value = requireExactInt(obj["value"], "defects[$i].value")
                    out.add(CmosDefectPixel(x, y, CmosDefectType.parse(typeRaw), value))
                }
                else -> throw IllegalArgumentException("Defect entry #$i must be [x, y, type, value] array or object")
            }
        }
        return out
    }

    private fun formatDouble(v: Double): String {
        val text = v.toString()
        return if (text.contains('.') || text.contains('E') || text.contains('e')) {
            text.lowercase(Locale.ROOT)
        } else {
            "$text.0"
        }
    }

    private fun requireBoolean(value: Any?, field: String): Boolean =
        value as? Boolean ?: throw IllegalArgumentException("Field '$field' must be a boolean")

    private fun requireExactLong(value: Any?, field: String): Long = when (value) {
        is Long -> value
        is Int -> value.toLong()
        else -> throw IllegalArgumentException("Field '$field' must be an exact integer")
    }

    private fun requireExactInt(value: Any?, field: String): Int {
        val l = requireExactLong(value, field)
        require(l in Int.MIN_VALUE.toLong()..Int.MAX_VALUE.toLong()) { "Field '$field' out of 32-bit Int range: $l" }
        return l.toInt()
    }

    private fun requireFiniteDouble(value: Any?, field: String): Double = when (value) {
        is Double -> value.also { require(it.isFinite()) { "Field '$field' must be finite" } }
        is Long -> value.toDouble()
        is Int -> value.toDouble()
        else -> throw IllegalArgumentException("Field '$field' must be a finite number")
    }

    /** Minimal, strict RFC 8259 JSON parser tailored for config persistence (no external dependencies). */
    private class StrictJsonParser(private val src: String) {
        private var pos: Int = 0
        private val len: Int = src.length

        fun parseRootObject(): Map<String, Any?> {
            skipWhitespace()
            if (pos < len && src[pos] == '\uFEFF') {
                throw IllegalArgumentException("UTF-8 BOM is not allowed in CMOS defect config JSON")
            }
            return parseObject(depth = 0)
        }

        fun expectEof() {
            skipWhitespace()
            if (pos != len) {
                throw IllegalArgumentException("Unexpected trailing content at offset $pos")
            }
        }

        private fun parseValue(depth: Int): Any? {
            if (depth > 8) throw IllegalArgumentException("JSON nesting depth exceeded")
            skipWhitespace()
            if (pos >= len) throw IllegalArgumentException("Unexpected end of JSON input")
            return when (src[pos]) {
                '{' -> parseObject(depth + 1)
                '[' -> parseArray(depth + 1)
                '"' -> parseString()
                't' -> parseLiteral("true", true)
                'f' -> parseLiteral("false", false)
                'n' -> parseLiteral("null", null)
                '-', in '0'..'9' -> parseNumber()
                else -> throw IllegalArgumentException("Unexpected character '${src[pos]}' at offset $pos")
            }
        }

        private fun parseObject(depth: Int): Map<String, Any?> {
            expectChar('{')
            skipWhitespace()
            val map = LinkedHashMap<String, Any?>()
            if (peek('}')) {
                pos++
                return map
            }
            while (true) {
                skipWhitespace()
                if (!peek('"')) throw IllegalArgumentException("Expected string key at offset $pos")
                val key = parseString()
                require(key !in map) { "Duplicate JSON key '$key'" }
                skipWhitespace()
                expectChar(':')
                map[key] = parseValue(depth)
                skipWhitespace()
                when {
                    peek(',') -> pos++
                    peek('}') -> {
                        pos++
                        return map
                    }
                    else -> throw IllegalArgumentException("Expected ',' or '}' in JSON object at offset $pos")
                }
            }
        }

        private fun parseArray(depth: Int): List<Any?> {
            expectChar('[')
            skipWhitespace()
            val list = ArrayList<Any?>()
            if (peek(']')) {
                pos++
                return list
            }
            while (true) {
                list.add(parseValue(depth))
                skipWhitespace()
                when {
                    peek(',') -> pos++
                    peek(']') -> {
                        pos++
                        return list
                    }
                    else -> throw IllegalArgumentException("Expected ',' or ']' in JSON array at offset $pos")
                }
            }
        }

        private fun parseString(): String {
            expectChar('"')
            val sb = StringBuilder()
            while (pos < len) {
                val c = src[pos++]
                when {
                    c == '"' -> return sb.toString()
                    c == '\\' -> {
                        if (pos >= len) throw IllegalArgumentException("Unterminated escape in string")
                        when (val esc = src[pos++]) {
                            '"' -> sb.append('"')
                            '\\' -> sb.append('\\')
                            '/' -> sb.append('/')
                            'b' -> sb.append('\b')
                            'f' -> sb.append('\u000C')
                            'n' -> sb.append('\n')
                            'r' -> sb.append('\r')
                            't' -> sb.append('\t')
                            'u' -> {
                                if (pos + 4 > len) throw IllegalArgumentException("Truncated \\u escape at offset $pos")
                                val hex = src.substring(pos, pos + 4)
                                val code = hex.toIntOrNull(16)
                                    ?: throw IllegalArgumentException("Invalid \\u escape '\\u$hex'")
                                sb.append(code.toChar())
                                pos += 4
                            }
                            else -> throw IllegalArgumentException("Invalid escape '\\$esc' at offset ${pos - 1}")
                        }
                    }
                    c.code < 0x20 -> throw IllegalArgumentException("Unescaped control char in string at offset ${pos - 1}")
                    else -> sb.append(c)
                }
            }
            throw IllegalArgumentException("Unterminated JSON string")
        }

        private fun parseNumber(): Any {
            val start = pos
            if (peek('-')) pos++
            if (pos >= len) throw IllegalArgumentException("Malformed number at offset $start")
            if (src[pos] == '0') {
                pos++
            } else if (src[pos] in '1'..'9') {
                while (pos < len && src[pos] in '0'..'9') pos++
            } else {
                throw IllegalArgumentException("Malformed number at offset $start")
            }
            var isFloat = false
            if (peek('.')) {
                isFloat = true
                pos++
                val fracStart = pos
                while (pos < len && src[pos] in '0'..'9') pos++
                if (pos == fracStart) throw IllegalArgumentException("Missing fraction digits at offset $start")
            }
            if (peek('e') || peek('E')) {
                isFloat = true
                pos++
                if (peek('+') || peek('-')) pos++
                val expStart = pos
                while (pos < len && src[pos] in '0'..'9') pos++
                if (pos == expStart) throw IllegalArgumentException("Missing exponent digits at offset $start")
            }
            val token = src.substring(start, pos)
            return if (isFloat) {
                token.toDoubleOrNull()?.takeIf { it.isFinite() }
                    ?: throw IllegalArgumentException("Invalid floating-point number '$token'")
            } else {
                token.toLongOrNull()
                    ?: throw IllegalArgumentException("Integer out of 64-bit Long range: '$token'")
            }
        }

        private fun parseLiteral(expected: String, result: Any?): Any? {
            if (!src.regionMatches(pos, expected, 0, expected.length)) {
                throw IllegalArgumentException("Expected '$expected' at offset $pos")
            }
            pos += expected.length
            return result
        }

        private fun expectChar(ch: Char) {
            if (pos >= len || src[pos] != ch) {
                throw IllegalArgumentException("Expected '$ch' at offset $pos")
            }
            pos++
        }

        private fun peek(ch: Char): Boolean = pos < len && src[pos] == ch

        private fun skipWhitespace() {
            while (pos < len) {
                when (src[pos]) {
                    ' ', '\t', '\n', '\r' -> pos++
                    else -> return
                }
            }
        }
    }
}
