package com.github.nyabanban.fuji.emulator.runtime

import java.nio.charset.StandardCharsets
import java.time.Instant

/**
 * Generates a self-contained single-file Neo-Swiss / Digital Brutalism HTML/CSS/JS
 * interactive performance report with zero external JS dependencies.
 *
 * Features:
 * - High-DPI native Canvas Speed Timeline (`Max Ceiling`, `Actual Speed`, `1.0x Ref`),
 *   8 step-driven geometric Canvas stamps (including 4-core activity stamp),
 *   CSS Subgrid KPI alignment, and dark/light dual theme.
 * - Live HTTP telemetry mode (`GET /api/profiler/report`, `POST /api/profiler/start|stop|reset`,
 *   auto-refresh, time-window presets `5s..5m/All`, `Mark T0 -> Latest`, `[From..To]` range picker)
 *   and Offline Snapshot mode (`file://` embedded JSON with full client-side interactivity).
 * - Full-width Pipeline Stage Breakdown, filterable/sortable Top 4 KiB MMIO Page Hotspots,
 *   Slice-Exit Reasons, Top Slice-Capping Devices, JIT Cache & Fastmem Invalidations,
 *   and Interactive JVM Call Tree (search highlight, Hot Path, Expand/Collapse, sibling sorting).
 */
object ProfilerHtmlReport {
    private const val TEMPLATE_RESOURCE = "/profiler/report-template.html"
    private const val JSON_PLACEHOLDER = "__FUJI_PROFILER_JSON__"

    private val htmlTemplate: String by lazy { loadResource(TEMPLATE_RESOURCE) }

    private fun loadResource(resourcePath: String): String {
        val stream = ProfilerHtmlReport::class.java.getResourceAsStream(resourcePath)
            ?: error("Missing bundled profiler report template: $resourcePath")
        return stream.use { String(it.readAllBytes(), StandardCharsets.UTF_8) }
    }

    internal fun escapeInlineScriptTag(scriptText: String): String =
        scriptText.replace(Regex("(?i)</script"), "<\\\\/script")

    internal fun escapeForInlineScript(json: String): String =
        json.replace("</", "<\\/")
            .replace("<!--", "<\\!--")
            .replace("\u2028", "\\u2028")
            .replace("\u2029", "\\u2029")

    fun render(report: Map<String, Any?>, generatedAt: Instant = Instant.now()): String {
        val payload = linkedMapOf<String, Any?>(
            "generatedAtUtc" to generatedAt.toString(),
            "report" to report,
        )
        val rawJson = Formats.json.writeValueAsString(payload)
        val safeJson = escapeForInlineScript(rawJson)
        return htmlTemplate.replace(JSON_PLACEHOLDER, safeJson)
    }
}
