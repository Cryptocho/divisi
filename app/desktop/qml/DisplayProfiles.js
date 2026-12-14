// Small JSON-backed profile store for per-screen display preferences.
// Keys are opaque screen hashes produced by DisplayMenu.qml.
var capacity = 16

function empty() {
    return {version: 1, order: [], profiles: ({})}
}

function validKey(key) {
    return typeof key === 'string' && /^[0-9a-f]{32}$/.test(key)
}

function validProfile(value) {
    return value && Number.isInteger(value.density) && value.density >= 0 && value.density <= 2
        && Number.isInteger(value.percent) && value.percent >= 85 && value.percent <= 140
}

function normalize(value) {
    let raw = value
    if (typeof raw === 'string') {
        if (raw.length > 8192) return empty()
        try { raw = JSON.parse(raw) } catch (_) { return empty() }
    }
    if (!raw || typeof raw !== 'object' || raw.version !== 1 || !raw.profiles || typeof raw.profiles !== 'object')
        return empty()

    const source = raw.profiles
    const requested = Array.isArray(raw.order) ? raw.order.slice() : []
    for (const key of Object.keys(source)) if (!requested.includes(key)) requested.push(key)
    const order = [], seen = new Set()
    for (const key of requested) {
        if (!validKey(key) || seen.has(key) || !validProfile(source[key])) continue
        seen.add(key); order.push(key)
    }
    const retained = order.slice(-capacity), profiles = ({})
    for (const key of retained) profiles[key] = {density: source[key].density, percent: source[key].percent}
    return {version: 1, order: retained, profiles: profiles}
}

function get(value, key) {
    if (!validKey(key)) return null
    const profile = normalize(value).profiles[key]
    return profile ? {density: profile.density, percent: profile.percent} : null
}

function put(value, key, density, percent) {
    const store = normalize(value)
    if (!validKey(key) || !Number.isInteger(density) || density < 0 || density > 2
            || !Number.isInteger(percent) || percent < 85 || percent > 140) return store
    if (!store.profiles[key]) store.order.push(key)
    store.profiles[key] = {density: density, percent: percent}
    while (store.order.length > capacity) delete store.profiles[store.order.shift()]
    return store
}
