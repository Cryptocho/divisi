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
function create(project,catalog,changes,snapshots = []) {
    const entities = new Map(), owners = new Map(), patternTracks = new Map()
    const noteParents = new Map(), noteValues = new Map()
    for (const key of ['tracks','devices','patterns','clips','modulations','automation','outputs','assets'])
        for (const item of project[key] || []) entities.set(item.id,item)
    const name = id => S.title(entities.get(id)?.name) || shortId(id)
    const rememberClip = clip => {
        if (!clip?.pattern_id || !clip.track_id) return
        if (!patternTracks.has(clip.pattern_id)) patternTracks.set(clip.pattern_id,new Set())
        patternTracks.get(clip.pattern_id).add(clip.track_id)
    }
    if (!snapshots.length) for (const clip of project.clips || []) rememberClip(clip)
    for (const pattern of project.patterns || []) for (const note of pattern.notes || []) {
        noteParents.set(note.id,pattern.id)
        noteValues.set(note.id,note)
    }
    for (const snapshot of snapshots || []) for (const row of snapshot || []) {
        const selector = row?.selector, object = row?.object
        if (!selector || !object) continue
        entities.set(selector.id,object)
        if (selector.entity === 'clip') rememberClip(object)
        else if (selector.entity === 'track') {
            for (const id of object.device_ids || []) owners.set(id,selector.id)
        } else if (selector.entity === 'pattern') {
            for (const note of object.notes || []) {
                noteParents.set(note.id,selector.id)
                noteValues.set(note.id,note)
            }
        } else if (selector.entity === 'device' && object.track_id) owners.set(selector.id,object.track_id)
    }
    for (const c of changes) {
        const s = c.selector
        if (s.field === '$entity') {
            entities.set(s.id,c.after || c.before)
            if (s.entity === 'clip') rememberClip(c.after || c.before)
            if (s.entity === 'note') {
                noteParents.set(s.id,s.parent_id)
                noteValues.set(s.id,c.after || c.before)
            }
            if (s.entity === 'track') for (const id of (c.after || c.before)?.device_ids || [])
                if (!owners.has(id)) owners.set(id,s.id)
            if (s.entity === 'device') {
                const device = c.after || c.before
                if (device?.track_id) owners.set(s.id,device.track_id)
            }
        }
        if (s.entity === 'clip') {
            rememberClip(c.after)
            rememberClip(c.before)
        }
        if (s.entity === 'note') noteParents.set(s.id,s.parent_id)
        if (s.field === 'device_ids') for (const id of c.after || []) owners.set(id,s.id)
    }
    for (const t of project.tracks || []) for (const id of t.device_ids || [])
        if (!owners.has(id)) owners.set(id,t.id)
    for (const device of project.devices || [])
        if (!owners.has(device.id) && device.track_id) owners.set(device.id,device.track_id)
    for (const snapshot of snapshots || []) for (const row of snapshot || []) {
        if (row?.selector?.entity === 'device' && row.object?.track_id && !owners.has(row.selector.id))
            owners.set(row.selector.id,row.object.track_id)
    }
    function trackNames(s) {
        const ids = new Set()
        const addDeviceOwner = id => { if (owners.get(id)) ids.add(owners.get(id)) }
        const pattern = id => {
            for (const trackId of patternTracks.get(id) || []) ids.add(trackId)
        }
        switch (s.entity) {
        case 'track': ids.add(s.id); break
        case 'clip': {
            const clip = entities.get(s.id) || {}
            if (clip.track_id) ids.add(clip.track_id)
            break
        }
        case 'note':
        case 'pattern': {
            const patternId = s.entity === 'note' ? s.parent_id || noteParents.get(s.id) : s.id
            pattern(patternId)
            break
        }
        case 'device': addDeviceOwner(s.id); break
        case 'automation': addDeviceOwner(entities.get(s.id)?.target?.device_id); break
        case 'modulation': {
            const item = entities.get(s.id) || {}
            addDeviceOwner(item.source_device_id)
            addDeviceOwner(item.target?.device_id)
            break
        }
        case 'send': if (s.parent_id) ids.add(s.parent_id); break
        case 'pad': addDeviceOwner(s.parent_id); break
        }
        return [...ids].map(name).filter(Boolean)
    }
    function qn(value) {
        if (value && typeof value === 'object' && Number.isFinite(value.numerator)
                && Number.isFinite(value.denominator) && value.denominator !== 0) return S.time(value)
        return Number.isFinite(value) ? value : null
    }
    function snapshotItem(change,snapshot) {
        if (snapshot === null) return null
        if (snapshot === undefined) return undefined
        const s = change.selector
        if (s.entity === 'note') {
            const patternId = s.parent_id || noteParents.get(s.id)
            const row = snapshot.find(row => row.selector?.entity === 'pattern'
                && row.selector.id === patternId)
            if (!row) return undefined
            return row.object?.notes?.find(note => note.id === s.id) || null
        }
        if (s.entity === 'clip') {
            const row = snapshot.find(row => row.selector?.entity === 'clip' && row.selector.id === s.id)
            return row ? row.object || null : undefined
        }
        return undefined
    }
    function snapshotObject(entity,id,snapshot) {
        if (snapshot === undefined) return entities.get(id) || null
        if (!Array.isArray(snapshot)) return null
        const row = snapshot.find(row => row?.selector?.entity === entity && row.selector.id === id && row.object)
        return row?.object || null
    }
    function snapshotProjectField(field,snapshot) {
        if (snapshot === undefined) return project[field]
        if (!Array.isArray(snapshot)) return null
        const row = snapshot.find(row => row?.selector?.entity === 'project' &&
            row.selector.id === project.id && row.selector.field === field)
        return row ? row.object : null
    }
    function tempoPoints(snapshot) {
        let source = snapshot === undefined ? project.tempo_map || [] : snapshotProjectField('tempo_map',snapshot)
        if (snapshot !== undefined && source === null && Array.isArray(snapshot))
            source = snapshot.filter(row => row?.selector?.entity === 'tempo_point' && row.object).map(row => row.object)
        if (!Array.isArray(source)) return []
        return source.map(point => ({at:qn(point.at),bpm:Number(point.bpm)}))
            .filter(point => point.at !== null && Number.isFinite(point.at) && point.at >= 0 &&
                Number.isFinite(point.bpm) && point.bpm > 0)
            .sort((a,b) => a.at - b.at)
    }
    function sampleRate(snapshot) {
        const raw = snapshot === undefined ? project.sample_rate : snapshotProjectField('sample_rate',snapshot)
        const rate = Number(raw || 0)
        return Number.isSafeInteger(rate) && rate > 0 ? rate : 0
    }
    function frameAtQN(position,snapshot) {
        const rate = sampleRate(snapshot), points = tempoPoints(snapshot)
        if (!rate || !Number.isFinite(position) || position < 0 || !points.length || points[0].at > 0)
            return null
        let cursor = 0, seconds = 0, bpm = points[0].bpm
        for (const point of points) {
            if (point.at > position) break
            if (point.at < cursor) continue
            seconds += (point.at - cursor) * 60 / bpm
            cursor = point.at
            bpm = point.bpm
        }
        seconds += (position - cursor) * 60 / bpm
        const frame = Math.floor(seconds * rate + 0.5)
        return Number.isSafeInteger(frame) && frame >= 0 ? frame : null
    }
    function qnAtFrame(frame,snapshot) {
        const rate = sampleRate(snapshot), points = tempoPoints(snapshot)
        if (!rate || !Number.isSafeInteger(frame) || frame < 0 || !points.length || points[0].at > 0)
            return null
        for (const point of points)
            if (frameAtQN(point.at,snapshot) === frame) return point.at
        const targetSeconds = frame / rate
        let cursor = 0, seconds = 0, bpm = points[0].bpm
        for (const point of points) {
            if (point.at <= cursor) { bpm = point.bpm; continue }
            const nextSeconds = seconds + (point.at - cursor) * 60 / bpm
            if (targetSeconds < nextSeconds) return cursor + (targetSeconds - seconds) * bpm / 60
            seconds = nextSeconds
            cursor = point.at
            bpm = point.bpm
        }
        return cursor + (targetSeconds - seconds) * bpm / 60
    }
    function clipRange(clip,snapshot) {
        if (!clip || typeof clip !== 'object') return null
        if (clip.timebase === 'absolute') {
            const anchor = Number(clip.absolute_frame_anchor), duration = Number(clip.absolute_duration_frames)
            const endFrame = anchor + duration
            if (!Number.isSafeInteger(anchor) || anchor < 0 || !Number.isSafeInteger(duration) ||
                    duration < 1 || !Number.isSafeInteger(endFrame)) return null
            const start = qnAtFrame(anchor,snapshot), end = qnAtFrame(endFrame,snapshot)
            return start !== null && end !== null && end > start ? {start:start,end:end} : null
        }
        const start = qn(clip.start), length = qn(clip.length)
        return start !== null && length !== null && Number.isFinite(start) && Number.isFinite(length) && length > 0
            ? {start:start,end:start + length} : null
    }
    function idQN(id) {
        if (typeof id !== 'string') return null
        const parts = id.split('/')
        if (parts.length === 1) return Number.isFinite(Number(parts[0])) ? Number(parts[0]) : null
        if (parts.length !== 2) return null
        const numerator = Number(parts[0]), denominator = Number(parts[1])
        return Number.isFinite(numerator) && Number.isFinite(denominator) && denominator !== 0
            ? numerator / denominator : null
    }
    function snapshotPattern(patternId,snapshot) {
        if (snapshot === undefined) return entities.get(patternId) || null
        if (snapshot === null || !Array.isArray(snapshot)) return null
        const row = snapshot.find(row => row?.selector?.entity === 'pattern'
            && row.selector.id === patternId)
        return row?.object || null
    }
    function noteIntervals(change,value,snapshot) {
        if (snapshot === null) return []
        const s = change.selector
        const snapshotNote = snapshotItem(change,snapshot)
        const note = snapshotNote !== undefined ? snapshotNote
            : value && typeof value === 'object' ? value
            : snapshot === undefined ? noteValues.get(s.id) : null
        if (!note || typeof note !== 'object') return []
        const patternId = s.parent_id || noteParents.get(s.id)
        if (!patternId) return []
        const clips = snapshot === undefined ? project.clips || []
            : Array.isArray(snapshot) && snapshot.length < 1000
                ? snapshot.filter(row => row?.selector?.entity === 'clip' && row.object)
                    .map(row => row.object)
                : null
        if (!clips || clips.length > 1000) return []
        const pattern = snapshotPattern(patternId,snapshot)
        const noteStart = qn(note.start), noteLength = qn(note.length)
        if (noteStart === null || noteLength === null || !Number.isFinite(noteStart)
                || !Number.isFinite(noteLength) || noteLength < 0) return []
        const noteEnd = noteStart + noteLength
        if (!Number.isFinite(noteEnd)) return []
        const ranges = []
        const add = (clipStart,clipLength,offset) => {
            if (!Number.isFinite(offset) || offset < 0 || offset >= clipLength) return
            const start = clipStart + offset
            const end = Math.min(clipStart + clipLength, start + noteLength)
            if (!Number.isFinite(start) || !Number.isFinite(end)) return
            if (noteLength === 0 || end > start) ranges.push([start,end])
        }
        for (const clip of clips) {
            if (clip?.pattern_id !== patternId || clip.timebase === 'absolute') continue
            const clipStart = qn(clip.start), clipLength = qn(clip.length)
            const sourceOffset = clip.source_offset === undefined || clip.source_offset === null
                ? 0 : qn(clip.source_offset)
            if (clipStart === null || clipLength === null || sourceOffset === null ||
                !Number.isFinite(clipStart) || !Number.isFinite(clipLength) || clipLength <= 0 ||
                !Number.isFinite(sourceOffset)) continue
            if (clip.loop === true) {
                let period = qn(clip.loop_duration)
                if (!(period > 0)) period = qn(pattern?.loop_duration)
                if (!(period > 0) || !Number.isFinite(period)) continue
                let phase = (noteStart - sourceOffset) % period
                if (phase < 0) phase += period
                const tolerance = Number.EPSILON
                    * Math.max(1,Math.abs(clipLength),Math.abs(phase),Math.abs(period)) * 8
                const lastCycle = Math.floor((clipLength - phase - tolerance) / period)
                if (lastCycle < 0 || phase >= clipLength - tolerance) continue
                add(clipStart,clipLength,phase)
                if (lastCycle > 0) add(clipStart,clipLength,phase + lastCycle * period)
                continue
            }
            const visibleStart = Math.max(0,noteStart - sourceOffset)
            const visibleEnd = Math.min(clipLength,noteEnd - sourceOffset)
            if (noteLength === 0) {
                add(clipStart,clipLength,visibleStart)
            } else if (visibleEnd > visibleStart) {
                ranges.push([clipStart + visibleStart,clipStart + visibleEnd])
            }
        }
        return ranges
    }
    function interval(change,value,snapshot) {
        const s = change.selector
        if (s.interval_start !== undefined && s.interval_end !== undefined) {
            const start = qn(s.interval_start), end = qn(s.interval_end)
            return start === null || end === null ? [] : [[start,end]]
        }
        if (s.entity === 'tempo_point' || s.entity === 'time_signature_point') {
            const at = idQN(s.id)
            return at === null ? [] : [[at,at]]
        }
        if (s.entity === 'automation' && (s.field === 'points' || s.field === '$entity')) {
            const points = Array.isArray(value) ? value : value?.points || []
            const times = points.map(point => qn(point.at)).filter(at => at !== null)
            return times.length ? [[Math.min(...times),Math.max(...times)]] : []
        }
        if (s.entity === 'note') return noteIntervals(change,value,snapshot)
        const historicalItem = snapshotItem(change,snapshot)
        const item = historicalItem !== undefined ? historicalItem
            : snapshot === undefined ? entities.get(s.id) : null
        if (s.entity === 'clip') {
            if (s.field === '$entity' || historicalItem !== undefined || snapshot !== undefined) {
                const clip = s.field === '$entity' ? value : historicalItem
                const range = clipRange(clip,snapshot)
                return range ? [[range.start,range.end]] : []
            }
            const clip = {}
            if (item) for (const key of Object.keys(item)) clip[key] = item[key]
            clip[s.field] = value
            const range = clipRange(clip,snapshot)
            if (range) return [[range.start,range.end]]
            if (clip.timebase === 'absolute') return []
            const start = qn(s.field === 'start' ? value : item?.start)
            const length = qn(s.field === 'length' ? value : item?.length)
            return start === null ? [] : [[start,length !== null && length > 0 ? start + length : start]]
        }
        if (s.field === '$entity') {
            const start = qn(value?.start ?? value?.at)
            const length = qn(value?.length)
            return start === null ? [] : [[start,length !== null && length > 0 ? start + length : start]]
        }
        if (s.field === 'at') {
            const at = qn(value)
            return at === null ? [] : [[at,at]]
        }
        if (value && typeof value === 'object' && value.at !== undefined) {
            const at = qn(value.at)
            return at === null ? [] : [[at,at]]
        }
        return []
    }
    function impact(change) {
        const tracks = trackNames(change.selector)
        const before = (snapshots || [])[0], after = (snapshots || [])[1]
        const ranges = []
        for (const [value,snapshot] of [[change.before,before],[change.after,after]])
            for (const range of interval(change,value,snapshot)) ranges.push({range,snapshot})
        return {tracks:[...new Set(tracks)],ranges:ranges}
    }
    function normalizeMeasure(value) {
        const nearest = Math.round(value)
        const tolerance = Number.EPSILON * Math.max(1,Math.abs(value)) * 8
        return Math.abs(value - nearest) <= tolerance ? nearest : value
    }
    function summary(changes) {
        const tracks = new Set()
        let firstBar = Infinity, lastBar = -Infinity
        for (const change of changes) {
            const item = impact(change)
            for (const track of item.tracks) tracks.add(track)
            for (const itemAt of item.ranges) {
                const [startQN,endQN] = itemAt.range
                const startMeasure = bar(startQN,itemAt.snapshot)
                const endMeasure = bar(endQN,itemAt.snapshot)
                if (startMeasure === null || endMeasure === null ||
                    !Number.isFinite(startMeasure) || !Number.isFinite(endMeasure)) continue
                const start = normalizeMeasure(startMeasure)
                const end = normalizeMeasure(endMeasure)
                const first = Math.max(1,Math.floor(start))
                const last = endQN === startQN ? first : Math.max(first,Math.ceil(end) - 1)
                firstBar = Math.min(firstBar,first)
                lastBar = Math.max(lastBar,last)
            }
        }
        const globalBaseValues = changes.length > 0 &&
            changes.every(change => change.selector?.entity === 'device'
                && change.selector?.field === 'parameters'
                && change.selector?.interval_start === undefined
                && change.selector?.interval_end === undefined)
        const trackList = [...tracks]
        const trackText = trackList.length
            ? trackList.slice(0,3).join('、') + (trackList.length > 3 ? ' 等 ' + trackList.length + ' 条轨道' : '')
            : '轨道位置未标明'
        if (globalBaseValues)
            return (trackList.length ? trackText + '  ·  全曲基础值' : '全曲基础值')
                + '  ·  ' + changes.length + ' 项'
        const barText = Number.isFinite(firstBar)
            ? '第 ' + firstBar + (lastBar > firstBar ? '–' + lastBar : '') + ' 小节'
            : '小节位置未标明'
        return trackText + '  ·  ' + barText + '  ·  ' + changes.length + ' 项'
    }
    function historySelectors() {
        const patternIds = new Set(), clipIds = new Set(), trackIds = new Set()
        const projectFields = new Set()
        const deviceIds = new Set(), automationIds = new Set(), modulationIds = new Set()
        const timelineEntities = ['note','pattern','clip','automation','tempo_point','time_signature_point']
        const ownerEntities = ['device','automation','modulation','track','pad','send']
        const needsTimeline = changes.some(change => timelineEntities.includes(change.selector.entity))
        const needsOwners = changes.some(change => ownerEntities.includes(change.selector.entity))
        if (needsTimeline)
            for (const field of ['sample_rate','tempo_map','time_signature_map']) projectFields.add(field)
        const addDevice = id => { if (id) deviceIds.add(id) }
        for (const change of changes) {
            const s = change.selector
            if (s.entity === 'note' && s.parent_id) patternIds.add(s.parent_id)
            if (s.entity === 'pattern') patternIds.add(s.id)
            if (s.entity === 'clip') {
                clipIds.add(s.id)
                for (const clip of [change.before,change.after]) {
                    if (clip?.pattern_id) patternIds.add(clip.pattern_id)
                    if (clip?.track_id) trackIds.add(clip.track_id)
                }
            }
            if (s.entity === 'device') addDevice(s.id)
            if (s.entity === 'track') trackIds.add(s.id)
            if (s.entity === 'send' && s.parent_id) trackIds.add(s.parent_id)
            if (s.entity === 'pad') addDevice(s.parent_id)
            if (s.entity === 'automation') {
                automationIds.add(s.id)
                for (const value of [entities.get(s.id),change.before,change.after])
                    addDevice(value?.target?.device_id)
            }
            if (s.entity === 'modulation') {
                modulationIds.add(s.id)
                for (const value of [entities.get(s.id),change.before,change.after]) {
                    addDevice(value?.source_device_id)
                    addDevice(value?.target?.device_id)
                }
            }
        }
        for (const clip of project.clips || []) if (patternIds.has(clip.pattern_id)) clipIds.add(clip.id)
        for (const clip of project.clips || []) if (clipIds.has(clip.id) && clip.track_id) trackIds.add(clip.track_id)
        if (needsOwners) for (const track of project.tracks || []) trackIds.add(track.id)
        const selectors = []
        for (const field of projectFields) selectors.push({entity:'project',id:project.id,field:field})
        for (const id of patternIds) selectors.push({entity:'pattern',id:id,field:'$entity'})
        for (const id of clipIds) selectors.push({entity:'clip',id:id,field:'$entity'})
        for (const id of trackIds) selectors.push({entity:'track',id:id,field:'$entity'})
        for (const id of deviceIds) selectors.push({entity:'device',id:id,field:'$entity'})
        for (const id of automationIds) selectors.push({entity:'automation',id:id,field:'$entity'})
        for (const id of modulationIds) selectors.push({entity:'modulation',id:id,field:'$entity'})
        return selectors.slice(0,1000)
    }
    function device(id) {
        const owner = name(owners.get(id)), kind = entities.get(id)?.kind
        return (owner ? owner + ' / ' : '') + (kind ? S.deviceName(kind) : shortId(id))
    }
    function spec(id,key) { return catalog[entities.get(id)?.kind]?.find(p => p.key === key) }
    function target(a) { return a ? device(a.device_id) + ' · ' + (spec(a.device_id,a.key)?.name || a.key) : '' }
    function bar(qn,snapshot) {
        if (snapshot === null || !Number.isFinite(qn) || qn < 0) return null
        // Historical labels use their captured meter rows, never today's project map.
        let source = snapshot === undefined ? (project.time_signature_map || [])
            : snapshotProjectField('time_signature_map',snapshot)
        if (snapshot !== undefined && source === null && Array.isArray(snapshot))
            source = snapshot.filter(row => row.selector?.entity === 'time_signature_point' && row.object)
                .map(row => row.object)
        if (!Array.isArray(source)) return null
        const meter = source.map(point => ({
            at:S.time(point.at), numerator:Number(point.numerator), denominator:Number(point.denominator)
        })).filter(point => Number.isFinite(point.at) && point.at >= 0 && point.numerator > 0 &&
            point.denominator > 0).sort((a,b) => a.at - b.at)
        let at = 0, measure = 1, length = 4
        for (const point of meter) {
            if (point.at > qn) break
            measure += Math.ceil((point.at - at) / length)
            at = point.at
            length = 4 * point.numerator / point.denominator
        }
        return measure + (qn - at) / length
    }
    function barLabel(qn,snapshot) {
        const measure = bar(qn,snapshot)
        return measure === null ? '小节位置未知' : S.fmt(measure,'')
    }
    function clipLabel(clip,snapshot) {
        if (!clip || typeof clip !== 'object') return '片段位置未知'
        if (clip.timebase === 'absolute') {
            const range = clipRange(clip,snapshot)
            if (range) return '绝对 · 第 ' + barLabel(range.start,snapshot) + ' 小节起 · ' +
                S.fmt(range.end - range.start,'拍')
            const anchor = Number(clip.absolute_frame_anchor), duration = Number(clip.absolute_duration_frames)
            return Number.isSafeInteger(anchor) && Number.isSafeInteger(duration)
                ? '绝对 · ' + anchor + ' 帧起 · ' + duration + ' 帧'
                : '绝对 · 工程帧位置未知'
        }
        return '第 ' + barLabel(S.time(clip.start),snapshot) + ' 小节起 · ' + beat(clip.length)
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
        if (s.entity === 'note') return (trackNames(s).join('、') || name(s.parent_id)) + ' / ' + shortId(s.id)
        if (s.entity === 'pattern') return trackNames(s).join('、') || name(s.id)
        if (s.entity === 'send') return name(s.parent_id)
        if (s.entity === 'pad') return device(s.parent_id)
        return name(s.id)
    }
    function describe(s,v,snapshot) {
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
        if (v.denominator) {
            if (s.entity !== 'clip' || s.field !== 'start') return beat(v)
            const clip = snapshotObject('clip',s.id,snapshot)
            if (!clip) return snapshot === undefined ? '小节位置未知' : '小节位置未知'
            if (clip.timebase === 'absolute') {
                const range = clipRange(clip,snapshot)
                return range ? '绝对 · 第 ' + barLabel(range.start,snapshot) + ' 小节'
                    : '绝对 · 帧 ' + Number(clip.absolute_frame_anchor || 0) + ' 起'
            }
            return '第 ' + barLabel(S.time(v),snapshot) + ' 小节'
        }
        if (s.field !== '$entity') {
            if (v.at) return '第 ' + barLabel(S.time(v.at),snapshot) + ' 小节 · ' + S.fmt(v.value,spec(item?.target?.device_id,item?.target?.key)?.unit)
            if (v.offset) return '偏移 ' + beat(v.offset) + ' · ' + S.fmt(v.value,'')
            return Object.keys(v).length + ' 个属性'
        }
        switch (s.entity) {
        case 'device': return S.deviceName(v.kind) + ' · ' + Object.keys(v.parameters || {}).length + ' 个参数' + (v.pads?.length ? ' · ' + v.pads.length + ' 个鼓垫' : '')
        case 'track': return (S.kinds[v.kind] || v.kind) + ' · ' + v.name + ' · ' + (v.device_ids || []).length + ' 台设备'
        case 'modulation': return (v.source_port || 'out') + ' · ' + depth(v,v.amount) + (v.bipolar ? ' · 双极' : ' · 单极')
        case 'automation': {
            const points = v.points || []
            return (modes[v.interpolation] || v.interpolation) + ' · ' + points.length + ' 点' + (points.length ? ' · 第 ' + barLabel(S.time(points[0].at),snapshot) + '–' + barLabel(S.time(points[points.length-1].at),snapshot) + ' 小节' : '')
        }
        case 'clip': return clipLabel(v,snapshot)
        case 'pattern': return (v.notes || []).length + ' 个音符 · ' + beat(v.loop_duration)
        case 'note': return pitch(v.pitch) + ' · 起 ' + beat(v.start) + ' · 长 ' + beat(v.length) + ' · 力度 ' + S.fmt(v.velocity,'%')
        case 'send': return name(v.target_track_id) + ' · ' + (v.pre_fader ? '推子前' : '推子后') + ' · ' + S.fmt(v.gain,'×')
        case 'asset': return v.channels + ' 声道 · ' + S.fmt(v.sample_rate,'Hz') + ' · ' + S.fmt(v.frames/v.sample_rate,'s')
        case 'pad': return (v.name || '鼓垫') + ' · ' + pitch(v.key) + ' · ' + (v.end_frame-v.start_frame) + ' 帧'
        case 'tempo_point': return '第 ' + barLabel(S.time(v.at),snapshot) + ' 小节 · ' + S.fmt(v.bpm,'BPM')
        case 'time_signature_point': return v.numerator + '/' + v.denominator
        default: return v.name || Object.keys(v).length + ' 个属性'
        }
    }
    return {title:title,subject:subject,describe:describe,impact:impact,summary:summary,
            historySelectors:historySelectors}
}
