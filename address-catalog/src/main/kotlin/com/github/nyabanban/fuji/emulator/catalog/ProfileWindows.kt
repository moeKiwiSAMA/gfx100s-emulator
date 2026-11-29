package com.github.nyabanban.fuji.emulator.catalog

/** Mutually exclusive, finite physical layouts. The default dictionary remains unchanged. */
internal fun profileWindowRows(data: Map<String,Any?>) = rows(data["profileWindows"] ?: emptyList<Any>())

internal fun selectedWindowRows(data: Map<String,Any?>, profiles: Map<String,String>): List<Map<String,Any?>> {
    var selected = rows(data["windows"])
    if (profiles.isNotEmpty()) {
        profileWindowRows(data).filter { profiles[it.text("componentId")] == it.text("profile") }.forEach { variant ->
            val removed = (variant["replacePortIds"] as List<*>).toSet()
            selected = selected.filter { it["portId"] !in removed } + rows(variant["windows"])
        }
    }
    val sorted = selected.sortedBy { it.long("base") }
    for (i in 1 until sorted.size) {
        val a = sorted[i - 1]
        val b = sorted[i]
        require(Math.addExact(a.long("base"), a.long("size")) <= b.long("base")) { "Selected profile windows overlap" }
    }
    val seenPorts = HashSet<Any?>(selected.size * 2)
    for (row in selected) {
        require(seenPorts.add(row["portId"])) { "Selected profile has duplicate ports" }
    }
    return selected
}

private data class ValidatedVariantSpans(
    val componentId: String,
    val replacedPorts: Set<String>,
    val addedSpans: List<Interval>,
    val addedPorts: Set<String>,
)

internal fun validateProfileWindows(data: Map<String,Any?>, id: (Map<String,Any?>)->Unit) {
    val variants = profileWindowRows(data)
    require(variants.size <= 32) { "Too many profile window alternatives" }
    val identities = HashSet<Pair<String,String>>()
    val defaults = rows(data["windows"])
    val defaultPorts = defaults.associateBy { it.text("portId") }
    val defaultSpans = defaults.map { it.text("portId") to Interval(it.long("base"), Math.addExact(it.long("base"), it.long("size"))) }
    val alternatePorts = HashSet<String>()
    val validatedVariants = ArrayList<ValidatedVariantSpans>(variants.size)
    variants.forEach { variant ->
        require(variant.keys == setOf("id","componentId","profile","replacePortIds","windows")) { "Invalid profile window declaration" }
        id(variant)
        val component = variant.text("componentId"); val profile = variant.text("profile")
        require(identities.add(component to profile)) { "Duplicate component/profile alternative" }
        val device = rows(data["devices"]).singleOrNull { it["componentId"] == component } ?: error("Alternative owner absent")
        require(profile in (device["profiles"] as? List<*>).orEmpty()) { "Alternative profile absent from owner" }
        val replaced = variant["replacePortIds"] as? List<*> ?: error("Alternative replacement ports required")
        require(replaced.isNotEmpty() && replaced.size <= 256 && replaced.all { it is String } && replaced.distinct().size == replaced.size) { "Invalid alternative replacement ports" }
        replaced.forEach { port -> require(defaultPorts[port]?.get("componentId") == component) { "Alternative must replace existing ports of its own component" } }
        val additions = rows(variant["windows"])
        require(additions.isNotEmpty() && additions.size <= 256) { "Invalid alternative windows" }
        val addedPortsSet = HashSet<String>(additions.size * 2)
        additions.forEach { w ->
            id(w)
            require(w["componentId"] == component && w["optional"] == true) { "Alternative windows must be opt-in and owned" }
            val portId = w.text("portId")
            require(portId !in defaultPorts && alternatePorts.add(portId)) { "Alternative port must be globally unique" }
            addedPortsSet.add(portId)
        }
        val selected = selectedWindowRows(data, mapOf(component to profile))
        val selectedIds = selected.map { it["id"] }.toSet()
        val addedSpans = additions.map { Interval(it.long("base"), Math.addExact(it.long("base"), it.long("size"))) }
        @Suppress("UNCHECKED_CAST")
        validatedVariants.add(ValidatedVariantSpans(component, (replaced as List<String>).toSet(), addedSpans, addedPortsSet))
        // Reuse every window/RAM/candidate/diagnostic check; static device/protocol/flash definitions
        // were already validated on the top-level catalog and are invariant across profileVariants.
        // Legacy single-read diagnostic hooks superseded by an opt-in alternative window are excluded for that variant.
        CatalogCompiler.validate((data - "profileWindows") + mapOf("windows" to selected,
            "mirrors" to rows(data["mirrors"] ?: emptyList<Any>()).filter { (it["windowIds"] as List<*>).all { name -> name in selectedIds } },
            "singleReadDiagnosticProfiles" to rows(data["singleReadDiagnosticProfiles"] ?: emptyList<Any>()).filter { p ->
                val pSpan = Interval(p.long("routeBase"), p.long("routeEndExclusive"))
                addedSpans.none { it.overlaps(pSpan) }
            }), validateStaticDefinitions = false)
    }
    // Independently selected owners must also be composable. Alternatives of one owner are exclusive.
    for (i in 0 until validatedVariants.size) {
        val a = validatedVariants[i]
        for (j in i + 1 until validatedVariants.size) {
            val b = validatedVariants[j]
            if (a.componentId == b.componentId) continue
            val combined = ArrayList<Interval>(defaultSpans.size + a.addedSpans.size + b.addedSpans.size)
            val ports = HashSet<String>((defaultSpans.size + a.addedPorts.size + b.addedPorts.size) * 2)
            for ((portId, span) in defaultSpans) {
                if (portId in a.replacedPorts || portId in b.replacedPorts) continue
                require(ports.add(portId)) { "Selected profile has duplicate ports" }
                combined.add(span)
            }
            for (portId in a.addedPorts) require(ports.add(portId)) { "Selected profile has duplicate ports" }
            for (portId in b.addedPorts) require(ports.add(portId)) { "Selected profile has duplicate ports" }
            combined.addAll(a.addedSpans)
            combined.addAll(b.addedSpans)
            combined.sortBy { it.base }
            for (k in 1 until combined.size) {
                require(combined[k - 1].endExclusive <= combined[k].base) { "Selected profile windows overlap" }
            }
        }
    }
}
