.pragma library
.import "Style.js" as S

const types = {device:'设备',modulation:'调制',automation:'自动化',track:'轨道',pattern:'乐句',note:'音符',
               clip:'片段',send:'发送',asset:'音源',pad:'鼓垫',tempo_point:'速度',time_signature_point:'拍号',
               output:'输出',project:'工程'}
const fields = {name:'名称',bpm:'速度',pan:'声像',color:'轨道颜色',muted:'静音',solo:'独听',enabled:'启用',
                output_id:'输出',fader_db:'推子',device_ids:'设备链',asset_ids:'音源绑定',kind:'类型',seed:'随机种子',
                gain:'增益',target_track_id:'目标轨',output_track_id:'输出轨',sidechain_track_id:'侧链轨',pre_fader:'推子前',
                sidechain_pre_fader:'推子前侧链',source_device_id:'调制源',source_port:'调制端口',amount:'调制深度',
                bipolar:'双极',mapping:'映射','target.key':'目标参数','target.device_id':'目标设备',points:'控制点',
                interpolation:'插值',start:'起点',length:'时长',loop_duration:'循环长度',pitch:'音高',velocity:'力度',
                channel:'通道',cents:'微调',pitch_expression:'音高曲线',pressure_expression:'压力曲线',
                timbre_expression:'音色曲线',loop:'循环',timebase:'时间基准',track_id:'轨道',pattern_id:'乐句',
                asset_id:'音源',source_offset:'源偏移',source_start_frame:'裁剪起点',source_end_frame:'裁剪终点',
                absolute_frame_anchor:'绝对起点',absolute_duration_frames:'绝对时长',transpose:'移调',choke_group:'互斥组'}
const units = {bpm:'BPM',fader_db:'dB',pan:'%',velocity:'%',transpose:'st',cents:'ct',tuning_cents:'ct',gain:'×',
               attack_ms:'ms',release_ms:'ms',decay_ms:'ms',sample_rate:'Hz'}
const modes = {linear:'线性',step:'阶梯',cubic:'平滑',musical:'节拍',absolute:'绝对时间'}
function pitch(n) { return ['C','C♯','D','D♯','E','F','F♯','G','G♯','A','A♯','B'][n%12] + (Math.floor(n/12)-1) }
function beat(t) { return S.fmt(S.time(t),'拍') }
function shortId(id) { return (id || '').slice(-10) }

// Newly added objects exist only in the diff, so include them in name lookups
// without inserting anything into the current project projection.
function create(project,catalog,changes) {
    const entities = new Map(), owners = new Map()
    for (const key of ['tracks','devices','patterns','clips','modulations','automation','outputs','assets'])
        for (const item of project[key] || []) entities.set(item.id,item)
    for (const c of changes) {
        if (c.selector.field === '$entity') entities.set(c.selector.id,c.after || c.before)
        if (c.selector.field === 'device_ids') for (const id of c.after || []) owners.set(id,c.selector.id)
    }
    for (const t of project.tracks || []) for (const id of t.device_ids || [])
        if (!owners.has(id)) owners.set(id,t.id)
    const name = id => S.title(entities.get(id)?.name) || shortId(id)
    function device(id) {
        const owner = name(owners.get(id)), kind = entities.get(id)?.kind
        return (owner ? owner + ' / ' : '') + (kind ? S.deviceName(kind) : shortId(id))
    }
    function spec(id,key) { return catalog[entities.get(id)?.kind]?.find(p => p.key === key) }
    function target(a) { return a ? device(a.device_id) + ' · ' + (spec(a.device_id,a.key)?.name || a.key) : '' }
    function bar(qn) {
        const meter = project.time_signature_map || []
        let at = 0, measure = 1, length = 4
        for (const m of meter) {
            const next = S.time(m.at)
            if (next > qn) break
            measure += Math.ceil((next-at)/length); at = next
            length = 4*m.numerator/m.denominator
        }
        return S.fmt(measure+(qn-at)/length,'')
    }
    function depth(m,v) {
        const unit = ['exponential','octave','octaves'].includes(m?.mapping) ? 'oct' : spec(m?.target?.device_id,m?.target?.key)?.unit
        return S.fmt(v,unit)
    }
    function title(change) {
        const s = change.selector, type = types[s.entity] || s.entity
        if (s.field === '$entity') return (change.after ? '新增' : '移除') + type
        const label = s.entity === 'device' && s.field === 'parameters' ? spec(s.id,s.key)?.name : fields[s.field]
        return type + '   ·   ' + (label || s.key || s.field)
    }
    function subject(s) {
        const item = entities.get(s.id)
        if (s.entity === 'device') return device(s.id)
        if (s.entity === 'modulation') return device(item?.source_device_id) + ' → ' + target(item?.target)
        if (s.entity === 'automation') return target(item?.target) || name(s.id)
        if (s.entity === 'clip') return name(item?.track_id) + '   /   ' + name(item?.pattern_id || item?.asset_id)
        if (s.entity === 'note') return name(s.parent_id) + '   /   ' + shortId(s.id)
        if (s.entity === 'send') return name(s.parent_id)
        if (s.entity === 'pad') return device(s.parent_id)
        return name(s.id)
    }
    function describe(s,v) {
        if (v === undefined || v === null) return '无'
        const item = entities.get(s.id)
        if (Array.isArray(v)) {
            if (s.field === 'device_ids') return v.map(id => S.deviceName(entities.get(id)?.kind || shortId(id))).join(' → ') || '空链'
            return v.length + ' 项'
        }
        if (typeof v === 'boolean') return v ? '开' : '关'
        if (typeof v === 'number') {
            if (s.field === 'pitch') return pitch(v)
            if (s.field === 'channel') return String(v+1)
            if (s.entity === 'modulation' && s.field === 'amount') return depth(item,v)
            const unit = spec(s.id,s.key)?.unit || units[s.field] || (/frames?$/.test(s.field) ? '帧' : '')
            return S.fmt(v,unit)
        }
        if (typeof v === 'string') {
            if (s.field.endsWith('_id')) return name(v) || '无'
            if (s.field === 'uri') return '音源引用'
            return modes[v] || S.kinds[v] || S.deviceTypes[v] || v
        }
        if (v.denominator) return s.entity === 'clip' && s.field === 'start' ? '第 ' + bar(S.time(v)) + ' 小节' : beat(v)
        if (s.field !== '$entity') {
            if (v.at) return '第 ' + bar(S.time(v.at)) + ' 小节 · ' + S.fmt(v.value,spec(item?.target?.device_id,item?.target?.key)?.unit)
            if (v.offset) return '偏移 ' + beat(v.offset) + ' · ' + S.fmt(v.value,'')
            return Object.keys(v).length + ' 个属性'
        }
        switch (s.entity) {
        case 'device': return S.deviceName(v.kind) + ' · ' + Object.keys(v.parameters || {}).length + ' 个参数' + (v.pads?.length ? ' · ' + v.pads.length + ' 个鼓垫' : '')
        case 'track': return (S.kinds[v.kind] || v.kind) + ' · ' + v.name + ' · ' + (v.device_ids || []).length + ' 台设备'
        case 'modulation': return (v.source_port || 'out') + ' · ' + depth(v,v.amount) + (v.bipolar ? ' · 双极' : ' · 单极')
        case 'automation': {
            const points = v.points || []
            return (modes[v.interpolation] || v.interpolation) + ' · ' + points.length + ' 点' + (points.length ? ' · 第 ' + bar(S.time(points[0].at)) + '–' + bar(S.time(points[points.length-1].at)) + ' 小节' : '')
        }
        case 'clip': return '第 ' + bar(S.time(v.start)) + ' 小节起 · ' + beat(v.length)
        case 'pattern': return (v.notes || []).length + ' 个音符 · ' + beat(v.loop_duration)
        case 'note': return pitch(v.pitch) + ' · 起 ' + beat(v.start) + ' · 长 ' + beat(v.length) + ' · 力度 ' + S.fmt(v.velocity,'%')
        case 'send': return name(v.target_track_id) + ' · ' + (v.pre_fader ? '推子前' : '推子后') + ' · ' + S.fmt(v.gain,'×')
        case 'asset': return v.channels + ' 声道 · ' + S.fmt(v.sample_rate,'Hz') + ' · ' + S.fmt(v.frames/v.sample_rate,'s')
        case 'pad': return (v.name || '鼓垫') + ' · ' + pitch(v.key) + ' · ' + (v.end_frame-v.start_frame) + ' 帧'
        case 'tempo_point': return '第 ' + bar(S.time(v.at)) + ' 小节 · ' + S.fmt(v.bpm,'BPM')
        case 'time_signature_point': return v.numerator + '/' + v.denominator
        default: return v.name || Object.keys(v).length + ' 个属性'
        }
    }
    return {title:title,subject:subject,describe:describe}
}
