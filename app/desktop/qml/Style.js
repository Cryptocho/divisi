.pragma library

const face = 'Noto Sans CJK SC'
const mono = 'JetBrains Mono'
const ink = '#eeede8'
const sub = '#abb1bb'
const dim = '#8d949f'
const line = '#393e46'
const edge = '#101216'
const recess = '#181b20'
const panel = '#22262c'
const light = '#2c3138'
const hover = '#39404a'
const amber = '#ffbd63'
const lilac = '#c2a2ff'
const mint = '#68d3bb'
const red = '#ff817c'
const colors = ['#f48977', '#ecac68', '#ddc967', '#62cec2', '#7caae9', '#5fc3e8',
                '#77d7af', '#afd579', '#9caec7', '#d98fa3', '#e7cda5', '#98caca']
const kinds = { instrument: '乐器', audio: '音频', bus: '总线', master: '主控', reference: '参考' }
const deviceTypes = { synth: '合成器', envelope: '包络跟随器', gain: '增益', filter: '滤波器',
                      saturation: '饱和', reverb: '混响', compressor: '压缩', limiter: '限幅',
                      equalizer: '均衡器', stereo_width: '立体声宽度',
                      sampler: '采样器', drums: '鼓架', delay: '延迟', eq: '均衡器', lfo: '低频振荡器', macro: '宏控制器',
                      modular: '模块合成器', mastering: '母带处理器' }
function instrument(kind) { return ['synth', 'sampler', 'drums', 'modular'].includes(kind) }
function deviceName(kind) { return deviceTypes[kind] || kind }
function title(name) { return String(name || '').split(' · ')[0] }
function trackColor(track, index) {
    return /^#[0-9A-Fa-f]{6}$/.test(track.color) ? track.color : colors[index % colors.length]
}
function clamp(n, low, high) { return Math.max(low, Math.min(n, high)) }
function time(at) { return at ? at.numerator / at.denominator : 0 }
function pad(n, length) { return String(n).padStart(length || 2, '0') }
function bars(q, musicTime) {
    const position = musicTime && Number.isFinite(q) ? musicTime.positionAt(q) : null
    if (position?.valid) {
        const fraction = Math.max(0, Math.min(0.999999999, Number(position.fraction)))
        const ticks = Math.min(959, Math.floor(fraction * 960))
        return pad(position.bar, 3) + ' . ' + position.beat + ' . ' + pad(ticks, 3)
    }
    const ticks = Math.max(0, Math.floor(q * 960))
    return pad(1 + Math.floor(ticks / 3840), 3) + ' . ' + (1 + Math.floor(ticks / 960) % 4)
        + ' . ' + pad(ticks % 960, 3)
}
function db(peak) { return peak > 0.000001 ? (20 * Math.log10(peak)).toFixed(1) : '−∞' }
const units = { normalized:'', linear:'', octave:'oct', octaves:'oct', semitones:'st', cents:'ct', voices:'声部', enum:'', bool:'' }
// Sparse patches inherit a stored parent only until the child is explicitly authored.
function parameterBase(values,spec) {
    if (!spec) return undefined
    return values?.[spec.key] ?? (spec.legacy_parent_key ? values?.[spec.legacy_parent_key] : undefined) ?? spec.defaultValue
}
function sourceValue(sources,id,port) {
    if (typeof sources === 'number') return sources
    return sources?.find?.(s => s.source_device_id === id && (!port || (s.source_port || 'out') === port))?.value
}
function fmt(v, unit) {
    if (v === undefined || v === null || !Number.isFinite(v)) return '—'
    const suffix = units[unit] ?? unit
    if (unit === '%') v *= 100
    return Number(v.toFixed(Math.abs(v) > 100 ? 1 : 3)).toString() + (suffix ? ' ' + suffix : '')
}
function byId(array, id) { return array && array.find(item => item.id === id) }
function instrumentIcon(kind) {
    return kind === 'instrument' ? 'keys' : kind === 'bus' ? 'route' : kind === 'master' ? 'mix' : 'wave'
}
