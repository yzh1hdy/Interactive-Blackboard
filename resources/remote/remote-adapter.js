const remoteState = {
    hostW: 1920, hostH: 1080,
    rect: { x: 0, y: 0, width: innerWidth, height: innerHeight },
    socket: null, connected: false,
    clientId: Math.random().toString(36).slice(2, 9),
    pointers: new Map(), outgoing: new Set(), active: new Map(), finished: new Map(), committed: new Set(),
    sendQueue: [], acks: new Set(),
    nextId: 1, renderQueued: false, renderAt: 0, toolbarBaseWidth: 0,
    overlay: null, overlayCtx: null, latencyMs: null, lastPingAt: 0,
    toolbarScale: 0.78,
    controlMode: 'collaboration',
    controlSurface: null, controlCtx: null,
    controlBuffer: null, controlBufferCtx: null,
    controlQueue: [], controlDecoding: false, controlPaintQueued: false, controlRefreshAt: 0,
    controlFrameTimes: [], controlFps: null, controlFpsUpdatedAt: 0,
    videoCodec: '', videoEl: null, mediaSource: null, sourceBuffer: null,
    videoQueue: [], videoAppending: false, videoInitSent: false, msOpen: false,
    // 协同展台：主机相册展台开关、批注画布拖拽/缩放同步
    stageActive: false, viewGesture: false, viewSendTimer: 0, viewLocalUntil: 0,
    applyingView: false
};
let remoteApplyingSnapshot = false;
let remoteLocalPanning = false;
let remotePingTimer = null;
function remoteBeginPan() { remoteLocalPanning = true; }
function remoteEndPan() { remoteLocalPanning = false; }
function remoteBeginView() { remoteState.viewGesture = true; }
function remoteEndView() { remoteState.viewGesture = false; }

// 上传本机照片：拆成多个小二进制帧，每片带序号/总数，主机重组后落盘并广播。
// 单次 ws.send() 的数 MB 大帧会由浏览器自动切片，任一切片异常整张图就报废，
// 且发送缓冲无背压。分块后每片独立、可限速，断线也能立刻通知上层重试。
window.remoteSendPhoto = function (name, bytes) {
    if (!name || !bytes || !bytes.length) return false;
    const CHUNK = 192 * 1024;
    const total = Math.ceil(bytes.length / CHUNK);
    if (total > 512) return false;
    const encoder = new TextEncoder();
    let seq = 0;
    let stopped = false;
    const lost = function () {
        if (stopped) return;
        stopped = true;
        if (typeof window.onRemoteUploadLost === 'function') window.onRemoteUploadLost();
    };
    const pump = function () {
        if (stopped) return;
        const ws = remoteState.socket;
        if (!ws || ws.readyState !== 1) { lost(); return; }
        while (seq < total) {
            if (ws.bufferedAmount > 1024 * 1024) break;
            const start = seq * CHUNK;
            const end = Math.min(bytes.length, start + CHUNK);
            const header = encoder.encode('IBUPC\n' + name + '\n' + seq + '\n' + total + '\n');
            const frame = new Uint8Array(header.length + (end - start));
            frame.set(header, 0);
            frame.set(bytes.subarray(start, end), header.length);
            try { ws.send(frame); } catch (err) { lost(); return; }
            ++seq;
        }
        if (seq < total) setTimeout(pump, 20);
    };
    pump();
    return true;
};

// 展台批注画布的缩放/平移：节流后按舞台归一化坐标发给主机，由主机广播权威快照。
function remoteSendView() {
    if (!remoteState.stageActive || remoteState.applyingView || remoteState.viewSendTimer) return;
    remoteState.viewSendTimer = setTimeout(function () {
        remoteState.viewSendTimer = 0;
        const v = state.videoView || { scale: 1, tx: 0, ty: 0 };
        remoteState.viewLocalUntil = performance.now() + 500;
        remoteSend({
            type: 'videoView',
            scale: remoteCompact(v.scale),
            tx: remoteCompact(v.tx / remoteState.rect.width),
            ty: remoteCompact(v.ty / remoteState.rect.height)
        });
    }, 40);
}

window.remoteApplyStageView = function (m) {
    if (remoteState.viewGesture || remoteState.viewSendTimer ||
        performance.now() < remoteState.viewLocalUntil) return;
    const scale = Math.max(1, Math.min(8, m.viewScale || 1));
    const tx = (m.viewTX || 0) * remoteState.rect.width;
    const ty = (m.viewTY || 0) * remoteState.rect.height;
    const v = state.videoView || (state.videoView = { scale: 1, tx: 0, ty: 0 });
    if (Math.abs(v.scale - scale) < 0.0005 && Math.abs(v.tx - tx) < 0.5 &&
        Math.abs(v.ty - ty) < 0.5) return;
    v.scale = scale; v.tx = tx; v.ty = ty;
    remoteState.applyingView = true;
    try {
        applyViewTransform();
        if (typeof applyViewToContexts === 'function') applyViewToContexts();
        if (typeof renderAll === 'function') renderAll();
        remoteDrawOverlay();
    } finally {
        remoteState.applyingView = false;
    }
};

window.remoteUpdateStageButton = function (on) {
    const text = document.getElementById('remote-stage-text');
    if (text) text.textContent = on ? '退出展台' : '展台模式';
    const btn = document.getElementById('remote-stage-btn');
    if (btn) btn.classList.toggle('active', !!on);
};

window.refreshWebPage = function () {
    if (typeof closeMoreMenu === 'function') closeMoreMenu(false);
    location.reload();
};

// 小工具栏「退出展台」按钮：不依赖本地 stageActive 推断，直接发退出协议并复位界面。
window.remoteStageExit = function () {
    if (typeof closeMoreMenu === 'function') closeMoreMenu(false);
    remoteSend({ type: 'videoMode', on: 'false' });
    remoteState.stageActive = false;
    remoteUpdateStageButton(false);
    if (typeof window.onRemoteStageSnapshot === 'function') {
        window.onRemoteStageSnapshot({
            videoActive: false, albumOnly: false, photoName: '',
            viewScale: 1, viewTX: 0, viewTY: 0
        });
    }
};
window.remoteStageToggle = function () {
    if (typeof closeMoreMenu === 'function') closeMoreMenu(false);
    if (remoteState.stageActive) { window.remoteStageExit(); return; }
    remoteSend({ type: 'videoMode', on: 'true' });
    remoteState.stageActive = true;
    remoteUpdateStageButton(true);
    if (typeof window.onRemoteStageSnapshot === 'function') {
        window.onRemoteStageSnapshot({
            videoActive: true, albumOnly: true, photoName: '',
            viewScale: 1, viewTX: 0, viewTY: 0
        });
    }
};

function remoteSend(obj) {
    const text = JSON.stringify(obj);
    const ws = remoteState.socket;
    if (ws && ws.readyState === 1) ws.send(text);
    else remoteState.sendQueue.push(text);
}
function remoteFlushSendQueue() {
    const ws = remoteState.socket;
    if (!ws || ws.readyState !== 1) return;
    const queue = remoteState.sendQueue.splice(0);
    for (const text of queue) ws.send(text);
}
function remoteCompact(value) { return Math.round(value * 100000) / 100000; }
function remoteUpdateStatus() {
    const status = document.getElementById('remote-status');
    if (!status) return;
    const latency = remoteState.latencyMs == null ? '--' : Math.round(remoteState.latencyMs);
    if (remoteState.controlMode === 'remote') {
        const fps = remoteState.controlFps == null ? '--' : remoteState.controlFps;
        status.textContent = `${latency} ms · ${fps} FPS`;
        const icon = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
        icon.setAttribute('viewBox', '0 0 24 24');
        icon.setAttribute('aria-hidden', 'true');
        icon.innerHTML = '<path d="M5 7h14M5 12h14M5 17h14"/>';
        status.appendChild(icon);
    } else {
        status.textContent = `已连接 · ${latency}ms`;
    }
}
function remoteIsPortrait() { return window.innerHeight > window.innerWidth; }
function remotePhysicalToLocal(cx, cy) {
    const pw = window.innerWidth, ph = window.innerHeight;
    if (remoteIsPortrait()) return { x: cy, y: pw - cx };
    return { x: cx, y: cy };
}
const remoteOriginalClientToLogical = clientToLogical;
// 主机快照中的笔迹坐标已经是「主机屏幕归一化坐标」（含展台缩放/平移），
// 网页端落笔也必须直接给出屏幕坐标，不能再扣除本地展台视图变换，否则两端重复变换。
// 展台视图变换只作用于照片容器（applyViewTransform 的 CSS transform）。
clientToLogical = function (cx, cy, pgOverride) {
    const local = remotePhysicalToLocal(cx, cy);
    const saved = state.videoView;
    state.videoView = { scale: 1, tx: 0, ty: 0 };
    try { return remoteOriginalClientToLogical(local.x, local.y, pgOverride); }
    finally { state.videoView = saved; }
}
function remoteStageScaleX() { return remoteState.rect.width / remoteState.hostW; }
function remoteStageScaleY() { return remoteState.rect.height / remoteState.hostH; }
function remoteToHost(p) {
    const sx = state.normalScrollX || 0;
    const sy = state.normalScrollY || 0;
    return {
        x: (p.x - sx) / remoteState.rect.width,
        y: (p.y - sy) / remoteState.rect.height
    };
}
function remoteFromHost(x, y) {
    return {
        x: x * remoteState.rect.width + (state.normalScrollX || 0),
        y: y * remoteState.rect.height + (state.normalScrollY || 0)
    };
}
function remoteHostWidth(width) { return width / remoteStageScaleX(); }
function remoteLocalWidth(width) { return width * remoteStageScaleX(); }
function remoteLocalDelta(dx, dy) {
    return remoteIsPortrait() ? [dy, -dx] : [dx, dy];
}
const remoteOriginalSetNormalScroll = window.setNormalScroll;
if (typeof remoteOriginalSetNormalScroll === 'function') {
    window.setNormalScroll = function (x, y) {
        if (!remoteApplyingSnapshot) {
            remoteSend({
                type: 'pan',
                x: remoteCompact(x / remoteState.rect.width),
                y: remoteCompact(y / remoteState.rect.height)
            });
        }
        remoteOriginalSetNormalScroll(x, y);
    };
}
function remoteQueuePoints(session, points) {
    if (!session || !points) return;
    for (const p of points) {
        const q = remoteToHost(p);
        session.pending.push([remoteCompact(q.x), remoteCompact(q.y)]);
    }
}
function remoteFlushPoints(onlySession) {
    for (const session of remoteState.pointers.values()) {
        if (onlySession && session !== onlySession) continue;
        if (!session.pending.length) continue;
        const points = session.pending.splice(0);
        remoteSend({ type: 'points', id: session.id, points });
    }
}
// 中间点由 pointermove 直接发送，不依赖显示帧回调。后台标签页、低功耗浏览器
// 或帧回调受节流时，requestAnimationFrame 可能暂停，不能让主机笔迹因此停在起点。
// WebSocket 会保留同一连接上的消息顺序；end 中的完整点列继续作为最终兜底。
function remotePointerStart(e) {
    if (e.pointerType === 'mouse' && e.button !== 0) return;
    if (state.shapeMode || (state.tool !== 'pen' && state.tool !== 'eraser')) return;
    if (remoteState.pointers.has(e.pointerId)) return;
    const p = clientToLogical(e.clientX, e.clientY);
    const tool = state.tool === 'eraser' || state.isMegaEraser ? 'eraser' : 'pen';
    const id = remoteState.clientId + '-' + remoteState.nextId++;
    const session = { id, tool, pending: [], allPoints: [p], activeStroke: null };
    remoteState.pointers.set(e.pointerId, session);
    remoteState.outgoing.add(id);
    if (tool === 'pen') {
        session.activeStroke = {
            tool: 'pen', color: penConfig.currentColor,
            width: penConfig.currentSize, points: [p]
        };
        remoteState.active.set(id, session.activeStroke);
    }
    const q = remoteToHost(p);
    remoteSend({
        type: 'begin', id, tool,
        color: penConfig.currentColor,
        width: remoteHostWidth(penConfig.currentSize),
        radius: remoteHostWidth(effEraserRadius()),
        x: remoteCompact(q.x), y: remoteCompact(q.y)
    });
    try { state.canvas.setPointerCapture(e.pointerId); } catch (_) {}
}
function remotePointerMove(e) {
    const session = remoteState.pointers.get(e.pointerId);
    if (!session) return;
    const coalesced = e.getCoalescedEvents ? e.getCoalescedEvents() : [e];
    const events = coalesced.length ? coalesced : [e];
    for (const sample of events) {
        const p = clientToLogical(sample.clientX, sample.clientY);
        remoteQueuePoints(session, [p]);
        session.allPoints.push(p);
        if (session.activeStroke) session.activeStroke.points.push(p);
    }
    // 当前事件内的全部合并采样一次发出，主机收到 points 后立即追加并呈现。
    remoteFlushPoints(session);
    remoteScheduleRender();
}
function remotePointerEnd(e, cancel) {
    const session = remoteState.pointers.get(e.pointerId);
    if (!session) return;
    const p = clientToLogical(e.clientX, e.clientY);
    remoteQueuePoints(session, [p]);
    session.allPoints.push(p);
    if (session.activeStroke) session.activeStroke.points.push(p);
    // end 自带完整轨迹，结束包不再重复发送 pending 增量。
    session.pending.length = 0;
    const finalPoints = session.allPoints.map(p => {
        const q = remoteToHost(p);
        return [remoteCompact(q.x), remoteCompact(q.y)];
    });
    remoteSend({ type: 'end', id: session.id, cancel: !!cancel, points: finalPoints });
    if (session.activeStroke && !cancel) remoteState.finished.set(session.id, session.activeStroke);
    remoteState.outgoing.delete(session.id);
    remoteState.acks.delete(session.id);
    remoteState.active.delete(session.id);
    remoteState.pointers.delete(e.pointerId);
    remoteScheduleRender();
}
function remoteScheduleRender() {
    if (remoteState.renderQueued) return;
    remoteState.renderQueued = true;
    const delay = Math.max(0, 1000 / 60 - (performance.now() - remoteState.renderAt));
    setTimeout(() => requestAnimationFrame(() => {
        remoteState.renderQueued = false;
        remoteState.renderAt = performance.now();
        remoteDrawOverlay();
    }), delay);
}

function remoteCanvasContainer() {
    if (state.canvas) return state.canvas.parentElement;
    return document.getElementById('canvas-container');
}

function remoteEnsureOverlay() {
    const host = remoteCanvasContainer();
    if (!state.canvas || !host) return;
    const dpr = window.devicePixelRatio || 1;
    const r = remoteState.rect;
    if (!remoteState.overlay) {
        remoteState.overlay = document.createElement('canvas');
        remoteState.overlay.id = 'remote-overlay';
        remoteState.overlayCtx = remoteState.overlay.getContext('2d');
        host.appendChild(remoteState.overlay);
    }
    remoteState.overlay.width = Math.max(1, Math.round(r.width * dpr));
    remoteState.overlay.height = Math.max(1, Math.round(r.height * dpr));
    remoteState.overlay.style.width = r.width + 'px';
    remoteState.overlay.style.height = r.height + 'px';
    const ctx = remoteState.overlayCtx;
    ctx.setTransform(1, 0, 0, 1, 0, 0);
    ctx.clearRect(0, 0, remoteState.overlay.width, remoteState.overlay.height);
    ctx.lineCap = 'round';
    ctx.lineJoin = 'round';
}

function remoteDrawOverlay() {
    if (!remoteState.overlayCtx || !state.ctx) return;
    const dpr = window.devicePixelRatio || 1;
    // 活动笔迹与主机快照使用同一套屏幕坐标契约，视图变换已烘焙在坐标里。
    const v = { scale: 1, tx: 0, ty: 0 };
    const r = state.videoRect || { x: 0, y: 0 };
    const s = v.scale || 1;
    const scrollX = (isNormalMode() && !state.doublePageMode) ? (state.normalScrollX || 0) : 0;
    const scrollY = isNormalMode() ? (state.normalScrollY || 0) : 0;
    const ctx = remoteState.overlayCtx;
    ctx.save();
    ctx.setTransform(1, 0, 0, 1, 0, 0);
    ctx.clearRect(0, 0, remoteState.overlay.width, remoteState.overlay.height);
    ctx.restore();
    ctx.setTransform(dpr * s, 0, 0, dpr * s,
        dpr * (v.tx + (r.x || 0) - s * scrollX),
        dpr * (v.ty + (r.y || 0) - s * scrollY));
    const original = state.ctx;
    state.ctx = ctx;
    for (const stroke of remoteState.active.values()) drawStroke(stroke);
    for (const stroke of remoteState.finished.values()) drawStroke(stroke);
    state.ctx = original;
}

function remoteViewport() {
    return remoteIsPortrait()
        ? { width: window.innerHeight, height: window.innerWidth }
        : { width: window.innerWidth, height: window.innerHeight };
}

function remoteFitStage() {
    const v = remoteViewport();
    const aspect = remoteState.hostW / remoteState.hostH;
    let w = v.width, h = w / aspect;
    if (h > v.height) { h = v.height; w = h * aspect; }
    w = Math.max(1, Math.floor(w)); h = Math.max(1, Math.floor(h));
    const x = Math.floor((v.width - w) / 2), y = Math.floor((v.height - h) / 2);
    remoteState.rect = { x, y, width: w, height: h };
    // 主工具栏在展台与普通模式下共用同一套样式与缩放，只由 CSS 换深灰背景。
    const toolbarScale = remoteState.toolbarScale;
    const root = document.documentElement.style;
    root.setProperty('--remote-toolbar-scale', toolbarScale);
    root.setProperty('--remote-left', x + 'px');
    root.setProperty('--remote-width', w + 'px');
    root.setProperty('--remote-bottom', (v.height - y - h) + 'px');
    const stageHost = remoteCanvasContainer();
    if (stageHost) {
        stageHost.style.left = x + 'px'; stageHost.style.top = y + 'px';
        stageHost.style.width = w + 'px'; stageHost.style.height = h + 'px';
    }
    const status = document.getElementById('remote-status');
    if (status) {
        // 状态组件固定在旋转根的 (8,8)：未旋转时即页面左上角且左/上等距；
        // 触屏竖屏自动旋转 90° 后旋转根逻辑原点落在页面右上角，因此同一组
        // left/top 会让组件自动定在页面右上角。
        status.style.left = '8px';
        status.style.top = '8px';
        status.style.bottom = 'auto';
    }
    const toolbar = document.getElementById('toolbar');
    if (toolbar) {
        // 网页工具栏按统一比例整体缩小；旋转坐标计算同步读取该比例。
        toolbar.style.zoom = toolbarScale;
        // 菜单是工具栏子元素，会随工具栏一起缩放，不能再次设置 zoom。
        requestAnimationFrame(() => {
            updateToolHighlight();
            syncIconInvertLayer();
        });
    }
}

function remoteConvertStroke(s) {
    const result = { color: s.color || '#ffffff', width: remoteLocalWidth(s.width || 2.5) };
    const point = p => remoteFromHost(p.x, p.y);
    if (s.kind === 'pen') {
        result.tool = 'pen';
        result.points = (s.pts || []).map(point);
    } else if (s.kind === 'circle') {
        result.tool = 'circle';
        const c = remoteFromHost(s.cx, s.cy);
        result.cx = c.x; result.cy = c.y; result.r = s.r * remoteState.rect.width;
    } else if (s.kind === 'line' || s.kind === 'dashed') {
        result.tool = s.kind;
        const a = remoteFromHost(s.x1, s.y1), b = remoteFromHost(s.x2, s.y2);
        result.x1 = a.x; result.y1 = a.y; result.x2 = b.x; result.y2 = b.y;
    } else if (s.kind === 'coord') {
        result.tool = 'coordinateSystem';
        const p = remoteFromHost(s.sx, s.sy);
        result.x = p.x; result.y = p.y; result.size = s.ssize * remoteState.rect.width;
    } else if (s.kind === 'quadrant') {
        result.tool = 'nonNegativeQuadrant';
        const p = remoteFromHost(s.sx, s.sy);
        result.x = p.x; result.y = p.y;
        result.widthPx = s.qw * remoteState.rect.width;
        result.heightPx = s.qh * remoteState.rect.height;
    } else return null;
    return result;
}

function remoteApplyMessage(m) {
    if (m.type === 'photoAck') {
        if (typeof window.onRemotePhotoAck === 'function') window.onRemotePhotoAck(m);
        return;
    }
    if (m.type === 'photoList') {
        if (typeof window.onRemotePhotoList === 'function') window.onRemotePhotoList(m);
        return;
    }
    if (m.type === 'videoCodec') {
        remoteState.videoCodec = m.codecs || '';
        if (remoteState.mediaSource && remoteState.msOpen && !remoteState.sourceBuffer) {
            remoteAttachSourceBuffer();
            remoteDrainVideoQueue();
        }
        return;
    }
    if (m.type === 'controlMode') {
        if (m.w > 0 && m.h > 0) {
            remoteState.hostW = m.w;
            remoteState.hostH = m.h;
            if (remoteState.controlMode === 'remote') {
                remoteFitStage();
                remoteLayoutControlSurface();
            }
        }
        return;
    }
    if (m.type === 'pong') {
        if (remoteState.lastPingAt) {
            remoteState.latencyMs = performance.now() - remoteState.lastPingAt;
            remoteUpdateStatus();
        }
        return;
    }
    if (remoteState.controlMode === 'remote') return;
    if (m.type === 'lottery') {
        if (m.open) showLotteryResult(String(m.student || ''), String(m.time || ''));
        else closeLottery(false);
        return;
    }
    if (m.type === 'snapshot') {
        remoteApplyingSnapshot = true;
        const liveSnapshot = m.mode === 'live';
        // 展台开关、当前照片与批注画布视图统一由主机权威快照驱动。
        remoteState.stageActive = !!(m.videoActive && m.albumOnly);
        if (typeof window.onRemoteStageSnapshot === 'function') {
            try { window.onRemoteStageSnapshot(m); } catch (err) { console.warn('展台状态同步失败:', err); }
        }
        // 活动期间的快照只用于校准活动轨迹，绝不能提前移除另一端刚完成的笔迹。
        // final 快照才是页面、历史和已完成笔迹的权威状态。
        if (!liveSnapshot) {
            for (const id of [...remoteState.finished.keys()]) {
                if (remoteState.committed.has(id)) {
                    remoteState.finished.delete(id);
                    remoteState.committed.delete(id);
                }
            }
        }
        const changed = remoteState.hostW !== m.w || remoteState.hostH !== m.h;
        remoteState.hostW = m.w; remoteState.hostH = m.h;
        if (changed) handleResize(); else remoteFitStage();
        for (const [id, stroke] of remoteState.active) {
            if (!remoteState.outgoing.has(id)) remoteState.active.delete(id);
        }
        for (const raw of m.active || []) {
            if (raw.id && remoteState.outgoing.has(raw.id)) continue;
            const converted = remoteConvertStroke(raw);
            if (converted && raw.id) remoteState.active.set(raw.id, converted);
        }
        if (!liveSnapshot) {
            state.strokes = (m.strokes || []).map(remoteConvertStroke).filter(Boolean);
            state.currentPage = m.page || 0;
            state.pages = new Array(Math.max(1, m.pages || 1)).fill(null);
            if (!remoteLocalPanning) {
                state.normalScrollX = -(m.panX || 0) * remoteState.rect.width;
                state.normalScrollY = -(m.panY || 0) * remoteState.rect.height;
                if (typeof applyViewToContexts === 'function') applyViewToContexts();
            }
            state.undoStack = [];
            state.erasingNow = new Set();
            state.eraseFrags = null;
        }
        updateUI();
        if (!liveSnapshot) renderAllPreservingTouches();
        remoteEnsureOverlay();
        remoteDrawOverlay();
        remoteApplyingSnapshot = false;
        return;
    }
    if (m.type === 'live') {
        for (const raw of m.active || []) {
            if (!raw.id || remoteState.outgoing.has(raw.id)) continue;
            // live 只携带当前活动笔迹的完整点列，直接替换而不追加，避免快照与
            // 增量包交叉时把片段首点误连到上一次终点。
            const converted = remoteConvertStroke(raw);
            if (converted) remoteState.active.set(raw.id, converted);
        }
        // live 是增量帧，不是活动笔迹的结束名单。停笔或暂时没有新采样时，
        // 必须保留已有主机笔迹；只有 snapshot 才能权威重建/移除活动笔迹。
        remoteScheduleRender();
        return;
    }
    if (m.type === 'commit' && m.id && remoteState.finished.has(m.id)) {
        remoteState.committed.add(m.id);
        return;
    }
    if (m.type === 'beginAck' && m.id) remoteState.acks.add(m.id);
    if (m.id && remoteState.outgoing.has(m.id)) return;
    if (m.type === 'begin' && m.tool === 'pen') {
        remoteState.active.set(m.id, {
            tool: 'pen', color: m.color, width: remoteLocalWidth(m.width),
            points: [remoteFromHost(m.x, m.y)]
        });
        remoteScheduleRender();
    } else if (m.type === 'points') {
        const s = remoteState.active.get(m.id);
        if (s) {
            for (const p of m.points || []) s.points.push(remoteFromHost(p[0], p[1]));
            remoteScheduleRender();
        }
    } else if (m.type === 'end') {
        remoteState.active.delete(m.id);
        remoteScheduleRender();
    }
}

// 抽学号由主机统一产生和关闭，网页端只展示主机下发的结果。
showLottery = function () { remoteSend({ type: 'lottery' }); };
const remoteOriginalCloseLottery = closeLottery;
closeLottery = function (notifyHost) {
    if (notifyHost !== false) remoteSend({ type: 'lotteryClose' });
    remoteOriginalCloseLottery();
};

function remoteConnect() {
    const ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws');
    remoteState.socket = ws;
    ws.binaryType = 'arraybuffer';
    ws.onopen = () => {
        remoteState.connected = true;
        remoteResetVideoSink();
        const status = document.getElementById('remote-status');
        status.classList.add('online');
        remoteState.latencyMs = null;
        remoteUpdateStatus();
        remoteState.finished.clear();
        remoteState.committed.clear();
        remoteSend({ type: 'hello' });
        remoteSend({ type: 'controlMode', mode: remoteState.controlMode });
        remoteFlushSendQueue();
        remoteFlushPoints();
        if (remotePingTimer) clearInterval(remotePingTimer);
        const ping = () => {
            remoteState.lastPingAt = performance.now();
            remoteSend({ type: 'ping', t: remoteState.lastPingAt });
        };
        ping();
        remotePingTimer = setInterval(ping, 2000);
    };
    ws.onmessage = e => {
        // 二进制帧：主机画面（整帧/局部区块/心跳），直接按 ArrayBuffer 处理，
        // 省掉 Blob → ArrayBuffer 的异步转换，降低每帧固定开销。
        if (typeof e.data !== 'string') {
            remoteReceiveControlFrame(e.data);
            return;
        }
        try { remoteApplyMessage(JSON.parse(e.data)); } catch (_) {}
    };
    ws.onclose = () => {
        remoteState.connected = false;
        if (typeof window.onRemoteUploadLost === 'function') window.onRemoteUploadLost();
        remoteControlPointers.clear();
        remoteResetVideoSink();
        if (remotePingTimer) { clearInterval(remotePingTimer); remotePingTimer = null; }
        remoteState.latencyMs = null;
        const status = document.getElementById('remote-status');
        status.classList.remove('online');
        if (remoteState.controlMode === 'remote') remoteUpdateStatus();
        else status.textContent = '连接断开，正在重连…';
        setTimeout(remoteConnect, 1200);
    };
    ws.onerror = () => ws.close();
}

function remoteSendShape(s) {
    if (!s) return;
    const msg = {
        type: 'shape', color: s.color || penConfig.currentColor,
        width: remoteHostWidth(s.width || penConfig.currentSize)
    };
    if (s.tool === 'circle') {
        const p = remoteToHost({ x: s.cx, y: s.cy });
        msg.kind = 'circle'; msg.cx = p.x; msg.cy = p.y; msg.r = s.r / remoteState.rect.width;
    } else if (s.tool === 'line' || s.tool === 'dashed') {
        const a = remoteToHost({ x: s.x1, y: s.y1 }), b = remoteToHost({ x: s.x2, y: s.y2 });
        msg.kind = s.tool; msg.x1 = a.x; msg.y1 = a.y; msg.x2 = b.x; msg.y2 = b.y;
    } else if (s.tool === 'coordinateSystem') {
        const p = remoteToHost({ x: s.x, y: s.y });
        msg.kind = 'coord'; msg.sx = p.x; msg.sy = p.y; msg.ssize = s.size / remoteState.rect.width;
    } else if (s.tool === 'nonNegativeQuadrant') {
        const p = remoteToHost({ x: s.x, y: s.y });
        msg.kind = 'quadrant'; msg.sx = p.x; msg.sy = p.y;
        msg.qw = s.widthPx / remoteState.rect.width; msg.qh = s.heightPx / remoteState.rect.height;
    } else return;
    remoteSend(msg);
}

// 禁用 WebView/C# 专用桥接；浏览器协同统一走 WebSocket。
postToHost = function () {};
showWebViewError = function () {};

// 协同展台由主机启动视频展台但不开启任何摄像头：屏蔽原版浏览器摄像头逻辑，
// 让「展台模式」开关与更多菜单的展台按钮走同一条协同消息。
startCamera = async function () {};
enumerateCameras = async function () {};
rotateVideoCW = function () {};
toggleVideoBackground = function () { window.remoteStageToggle(); };
confirmExitVideoMode = function () { window.remoteStageExit(); };
executeExitVideo = function () { window.remoteStageExit(); };

// zoomAt 的调用方传的是物理视口坐标（pointer/wheel 的 clientX/clientY），
// 而展台照片容器、state.videoRect 与 state.videoView 都处于旋转根的逻辑坐标系。
// 自动旋转后不换算，缩放中心就固定在舞台某一点而不是双指中点。
const remoteOriginalZoomAt = zoomAt;
zoomAt = function (sx, sy, factor) {
    const p = remotePhysicalToLocal(sx, sy);
    return remoteOriginalZoomAt(p.x, p.y, factor);
};

// 展台视图变换（拖动/缩放/滚轮）统一在这里打点，节流后发给主机同步。
// 该变换只作用于照片容器；批注画布/活动笔迹始终按主机屏幕坐标绘制。
const remoteOriginalApplyViewTransform = applyViewTransform;
applyViewTransform = function () {
    remoteOriginalApplyViewTransform();
    remoteSendView();
};

const remoteOriginalApplyViewToContexts = applyViewToContexts;
applyViewToContexts = function () {
    const saved = state.videoView;
    state.videoView = { scale: 1, tx: 0, ty: 0 };
    try { remoteOriginalApplyViewToContexts(); }
    finally { state.videoView = saved; }
};
// 形状预览层同样按屏幕坐标契约建立上下文变换，避免展台视图被重复应用。
const remoteOriginalStartShapeDraw = startShapeDraw;
startShapeDraw = function (shapeType) {
    const saved = state.videoView;
    state.videoView = { scale: 1, tx: 0, ty: 0 };
    try { return remoteOriginalStartShapeDraw(shapeType); }
    finally { state.videoView = saved; }
};
viewScale = function () { return 1; };

// 普通笔/擦除会话统一由下面的 Pointer 事件直接绑定。

// 原版形状吸附、预览与坐标系插入保持不变，只转发最终矢量。
const remoteOriginalFinishShape = finishShapeDraw;
finishShapeDraw = function (endX, endY, pg) {
    const before = state.strokes.length;
    remoteOriginalFinishShape(endX, endY, pg);
    for (let i = before; i < state.strokes.length; ++i) remoteSendShape(state.strokes[i]);
};
const remoteOriginalInsertCoordinate = insertCoordinateShape;
insertCoordinateShape = function (shapeType) {
    const before = state.strokes.length;
    remoteOriginalInsertCoordinate(shapeType);
    for (let i = before; i < state.strokes.length; ++i) remoteSendShape(state.strokes[i]);
};

const remoteOriginalRenderAll = renderAll;
renderAll = function () {
    remoteOriginalRenderAll();
    remoteEnsureOverlay();
    remoteDrawOverlay();
};

// 协同舞台是等比缩放后的矩形（竖屏还会整体旋转），不能按物理视口计算照片容器，
// 否则照片、批注画布与主机的 16:9 基准矩形会错位。
const photoViewEl = document.getElementById('album-photo-view');
syncVideoLayout = function () {
    const r = remoteState.rect;
    state.videoRect = { x: 0, y: 0, width: r.width, height: r.height };
    applyCanvasRect(r, false);
    if (state.videoBackgroundEnabled) {
        if (typeof videoWrap !== 'undefined' && videoWrap) {
            videoWrap.style.left = '0px';
            videoWrap.style.top = '0px';
            videoWrap.style.width = r.width + 'px';
            videoWrap.style.height = r.height + 'px';
        }
        if (state.albumViewing && photoViewEl) {
            photoViewEl.style.width = r.width + 'px';
            photoViewEl.style.height = r.height + 'px';
            photoViewEl.style.transform = 'translate(-50%, -50%)';
            photoViewEl.style.objectFit = 'contain';
            photoViewEl.style.objectPosition = 'center center';
        }
        applyViewTransform();
    } else {
        state.videoView = { scale: 1, tx: 0, ty: 0 };
        if (typeof videoWrap !== 'undefined' && videoWrap) {
            videoWrap.style.transform = '';
            videoWrap.style.transformOrigin = '';
        }
    }
    syncZoomResolution();
};

// 主机统一管理页面与历史，避免多个终端各自弹出/修改撤销栈。
undo = function () { remoteSend({ type: 'undo' }); };
executeClear = function () { closeClearModal(); remoteSend({ type: 'clear' }); };
clearAllPages = function () { remoteSend({ type: 'clear' }); };
addPage = function () {};
goToPage = function () {};
saveCurrentPage = function () {};

handleResize = function () {
    remoteFitStage();
    if (remoteState.controlMode === 'remote') remoteLayoutControlSurface();
    state.videoRect = { x: 0, y: 0, width: remoteState.rect.width, height: remoteState.rect.height };
    if (state.canvas) {
        applyCanvasRect(remoteState.rect, false);
        applyViewTransform();
        remoteEnsureOverlay();
        renderAll();
    }
};
getCanvasTargetRect = function () { return Object.assign({}, remoteState.rect); };
// 原版用 window.innerWidth/innerHeight 计算视频可见矩形；自动旋转后那是物理竖屏尺寸，
// 而舞台处于旋转容器的逻辑横屏坐标系，必须统一用协同舞台矩形，否则相册/批注布局错位。
computeVideoVisibleRect = function () { return Object.assign({}, remoteState.rect); };

const remoteRotateRoot = document.createElement('div');
remoteRotateRoot.id = 'remote-rotate-root';
for (const child of [...document.body.children]) {
    if (child.tagName !== 'SCRIPT') remoteRotateRoot.appendChild(child);
}
document.body.appendChild(remoteRotateRoot);

// 更多功能 -> 控制模式。远程模式只保留主机实时画面和左上角延迟按钮。
const moreMainGrid = document.getElementById('moreMenuMainGrid');
if (moreMainGrid) {
    const controlButton = document.createElement('button');
    controlButton.id = 'remote-control-mode';
    controlButton.className = 'more-menu-btn';
    controlButton.innerHTML = '<svg viewBox="0 0 24 24" width="25" height="25" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" style="display:block;flex:none">' +
        '<rect x="3" y="4" width="14" height="11" rx="2"/>' +
        '<path d="M7 19h7M10 15v4M14.5 12.8l3.7-6.2a1.6 1.6 0 0 1 2.7 1.6l-3.7 6.2-3.2 1.3z"/>' +
        '<path d="m17.9 7 2.4 1.5M14.5 12.8l2.7 1.6"/>' +
        '</svg><span>控制模式</span>';
    const lotteryButton = moreMainGrid.querySelector('button[onclick^="showLottery"]');
    moreMainGrid.insertBefore(controlButton, lotteryButton || null);
    controlButton.addEventListener('click', function (event) {
        event.preventDefault();
        event.stopPropagation();
        closeMoreMenu(false);
        remoteControlDialog.style.display = 'flex';
        remoteControlDialog.setAttribute('aria-hidden', 'false');
        remoteUpdateControlMode();
    });
}

// H.264 硬解画面：<video> + MediaSource，主机 H.264 硬编码分片经 WS 下发
remoteState.videoEl = document.createElement('video');
remoteState.videoEl.id = 'remote-control-video';
remoteState.videoEl.setAttribute('playsinline', '');
remoteState.videoEl.muted = true;
remoteState.videoEl.autoplay = true;
remoteState.videoEl.loop = false;
remoteState.videoEl.controls = false;
remoteState.videoEl.style.cssText = 'position:absolute;inset:0;width:100%;height:100%;object-fit:contain;background:#000;z-index:0;';
remoteRotateRoot.appendChild(remoteState.videoEl);

remoteState.controlSurface = document.createElement('canvas');
remoteState.controlSurface.id = 'remote-control-surface';
remoteState.controlSurface.setAttribute('aria-label', '主机实时画面，点击以远程控制');
remoteState.controlCtx = remoteState.controlSurface.getContext('2d', { alpha: true });
remoteState.controlSurface.style.cssText = 'position:absolute;inset:0;width:100%;height:100%;z-index:1;background:transparent;';
remoteRotateRoot.appendChild(remoteState.controlSurface);
const remoteControlPointers = new Map();
function remoteSendControlPointer(event, phase) {
    if (!remoteControlPointers.has(event.pointerId) && phase !== 'down') return;
    const point = remotePhysicalToLocal(event.clientX, event.clientY);
    const rect = remoteState.rect;
    const rawX = (point.x - rect.x) / rect.width;
    const rawY = (point.y - rect.y) / rect.height;
    if (phase === 'down' && (rawX < 0 || rawX > 1 || rawY < 0 || rawY > 1)) return;
    const x = Math.max(0, Math.min(1, rawX));
    const y = Math.max(0, Math.min(1, rawY));
    if (phase === 'down') remoteControlPointers.set(event.pointerId, { x, y });
    else if (remoteControlPointers.has(event.pointerId)) remoteControlPointers.set(event.pointerId, { x, y });
    const ws = remoteState.socket;
    if (ws && ws.readyState === 1) {
        remoteSend({ type: 'remoteTouch', id: String(event.pointerId), phase, x: remoteCompact(x), y: remoteCompact(y) });
    }
    if (phase === 'up' || phase === 'cancel') remoteControlPointers.delete(event.pointerId);
}
remoteState.controlSurface.addEventListener('pointerdown', event => {
    if (event.pointerType === 'mouse' && event.button !== 0) return;
    event.preventDefault();
    event.stopPropagation();
    remoteSendControlPointer(event, 'down');
    if (remoteControlPointers.has(event.pointerId)) {
        try { remoteState.controlSurface.setPointerCapture(event.pointerId); } catch (_) {}
    }
});
remoteState.controlSurface.addEventListener('pointermove', event => {
    if (!remoteControlPointers.has(event.pointerId)) return;
    event.preventDefault();
    event.stopPropagation();
    const samples = event.getCoalescedEvents ? event.getCoalescedEvents() : [event];
    for (const sample of samples.length ? samples : [event]) remoteSendControlPointer(sample, 'move');
});
function remoteEndControlPointer(event, phase) {
    if (!remoteControlPointers.has(event.pointerId)) return;
    event.preventDefault();
    event.stopPropagation();
    remoteSendControlPointer(event, phase);
}
remoteState.controlSurface.addEventListener('pointerup', event => remoteEndControlPointer(event, 'up'));
remoteState.controlSurface.addEventListener('pointercancel', event => remoteEndControlPointer(event, 'cancel'));
remoteState.controlSurface.addEventListener('lostpointercapture', event => remoteEndControlPointer(event, 'cancel'));
remoteState.controlSurface.addEventListener('contextmenu', event => event.preventDefault());

function remoteLayoutControlSurface() {
    const canvas = remoteState.controlSurface;
    if (!canvas) return;
    const viewport = remoteViewport();
    const dpr = window.devicePixelRatio || 1;
    const width = Math.max(1, Math.round(viewport.width * dpr));
    const height = Math.max(1, Math.round(viewport.height * dpr));
    if (canvas.width !== width || canvas.height !== height) {
        canvas.width = width;
        canvas.height = height;
    }
    canvas.style.width = viewport.width + 'px';
    canvas.style.height = viewport.height + 'px';
    remoteRenderControlFrame();
}

// 主机画面缓存：主机只下发变化区块，网页端把它贴到这张离屏画布上，
// 再按等比显示区域整体缩放上屏（等比缩放与旋转都在这一步完成）。
function remoteEnsureControlBuffer(w, h) {
    if (!(w > 0 && h > 0)) return;
    if (!remoteState.controlBuffer) {
        remoteState.controlBuffer = document.createElement('canvas');
        remoteState.controlBufferCtx = remoteState.controlBuffer.getContext('2d', { alpha: false });
        // 区块按 1:1 贴回缓存，关闭平滑避免每次贴图都做重采样
        remoteState.controlBufferCtx.imageSmoothingEnabled = false;
    }
    const buffer = remoteState.controlBuffer;
    if (buffer.width !== w || buffer.height !== h) {
        buffer.width = w;
        buffer.height = h;
        const ctx = remoteState.controlBufferCtx;
        ctx.fillStyle = '#0f261e';
        ctx.fillRect(0, 0, w, h);
    }
}

function remoteClearControlBuffer() {
    remoteState.controlQueue.length = 0;
    remoteState.controlDecoding = false;
    if (remoteState.controlBuffer) {
        remoteState.controlBufferCtx.clearRect(0, 0, remoteState.controlBuffer.width, remoteState.controlBuffer.height);
        remoteState.controlBufferCtx.fillStyle = '#0f261e';
        remoteState.controlBufferCtx.fillRect(0, 0, remoteState.controlBuffer.width, remoteState.controlBuffer.height);
    }
    const ctx = remoteState.controlCtx;
    const canvas = remoteState.controlSurface;
    if (ctx && canvas) { ctx.setTransform(1, 0, 0, 1, 0, 0); ctx.clearRect(0, 0, canvas.width, canvas.height); }
}

// JPEG 兜底：主机下发整帧/局部区块，按 1:1 贴到离屏缓存，再整体缩放上屏。
function remoteEnqueueJpeg(type, x, y, w, h, fw, fh, bytes) {
    remoteState.controlQueue.push({ type, x, y, w, h, fw, fh, bytes });
    if (remoteState.controlQueue.length > 24) remoteState.controlQueue.shift();
    remotePumpControlQueue();
}

function remotePumpControlQueue() {
    if (remoteState.controlDecoding) return;
    const item = remoteState.controlQueue.shift();
    if (!item) return;
    remoteState.controlDecoding = true;
    const blob = new Blob([item.bytes], { type: 'image/jpeg' });
    const url = URL.createObjectURL(blob);
    const img = new Image();
    const finish = function () {
        URL.revokeObjectURL(url);
        remoteState.controlDecoding = false;
        remotePumpControlQueue();
    };
    img.onload = function () { remoteApplyJpeg(item, img); finish(); };
    img.onerror = finish;
    img.src = url;
}

function remoteApplyJpeg(item, img) {
    const fw = item.fw || remoteState.hostW;
    const fh = item.fh || remoteState.hostH;
    remoteEnsureControlBuffer(fw, fh);
    const ctx = remoteState.controlBufferCtx;
    if (item.type === 3) {
        ctx.drawImage(img, 0, 0, fw, fh);
    } else {
        ctx.drawImage(img, item.x, item.y, item.w, item.h);
    }
    remoteRenderControlFrame();
}

function remoteRenderControlFrame() {
    const ctx = remoteState.controlCtx;
    const canvas = remoteState.controlSurface;
    if (!ctx || !canvas) return;
    ctx.setTransform(1, 0, 0, 1, 0, 0);
    ctx.clearRect(0, 0, canvas.width, canvas.height);
    const buf = remoteState.controlBuffer;
    if (!buf || !remoteState.hostW || !remoteState.hostH) return;
    const dpr = window.devicePixelRatio || 1;
    const r = remoteState.rect;
    const sx = (r.width * dpr) / remoteState.hostW;
    const sy = (r.height * dpr) / remoteState.hostH;
    ctx.setTransform(sx, 0, 0, sy, r.x * dpr, r.y * dpr);
    ctx.drawImage(buf, 0, 0);
}

function remoteScheduleControlPaint() {
    if (remoteState.controlPaintQueued) return;
    remoteState.controlPaintQueued = true;
    requestAnimationFrame(() => {
        remoteState.controlPaintQueued = false;
        remoteRenderControlFrame();
    });
}

// 主机帧率统计：只统计真正的画面帧（H.264 分片 / JPEG 块），心跳不计入。
function remotePruneFrameTimes(now) {
    while (remoteState.controlFrameTimes.length &&
           remoteState.controlFrameTimes[0] < now - 1000) {
        remoteState.controlFrameTimes.shift();
    }
}

function remoteRefreshFps(now) {
    if (now - remoteState.controlFpsUpdatedAt >= 250) {
        remoteState.controlFps = remoteState.controlFrameTimes.length;
        remoteState.controlFpsUpdatedAt = now;
        remoteUpdateStatus();
    }
}

function remoteControlTick() {
    const now = performance.now();
    remoteState.controlFrameTimes.push(now);
    remotePruneFrameTimes(now);
    remoteRefreshFps(now);
}

// 心跳：画面没有更新，只清理过期计时并把读数归零，不把心跳计入帧率。
function remoteHeartbeatTick() {
    const now = performance.now();
    remotePruneFrameTimes(now);
    remoteRefreshFps(now);
}

// 丢帧后请求整帧重同步（例如解码失败或队列积压主动丢弃时）
function remoteRequestControlRefresh() {
    const now = performance.now();
    if (now - remoteState.controlRefreshAt < 600) return;
    remoteState.controlRefreshAt = now;
    remoteSend({ type: 'controlRefresh' });
}

// ---- MSE / H.264 硬件解码 ----
function remoteEnsureMediaSource() {
    if (remoteState.mediaSource) return;
    const ms = new MediaSource();
    remoteState.mediaSource = ms;
    remoteState.videoEl.src = URL.createObjectURL(ms);
    ms.addEventListener('sourceopen', () => {
        remoteState.msOpen = true;
        remoteAttachSourceBuffer();
        remoteDrainVideoQueue();
        try { remoteState.videoEl.play().catch(function () {}); } catch (_) {}
    });
}

function remoteAttachSourceBuffer() {
    if (remoteState.sourceBuffer || !remoteState.mediaSource) return;
    const candidates = remoteState.videoCodec
        ? [remoteState.videoCodec, 'avc1.42E01E', 'avc1.4D401E', 'avc1.640028']
        : ['avc1.42E01E', 'avc1.4D401E', 'avc1.640028'];
    for (const cc of candidates) {
        const mime = 'video/mp4; codecs="' + cc + '"';
        if (window.MediaSource && !MediaSource.isTypeSupported(mime)) continue;
        try {
            const sb = remoteState.mediaSource.addSourceBuffer(mime);
            sb.mode = 'sequence';
            remoteState.sourceBuffer = sb;
            sb.addEventListener('updateend', remoteDrainVideoQueue);
            break;
        } catch (_) { /* 尝试下一种 codecs */ }
    }
}

function remoteDrainVideoQueue() {
    if (!remoteState.msOpen || !remoteState.sourceBuffer) return;
    if (remoteState.videoAppending) return;
    while (remoteState.videoQueue.length) {
        if (remoteState.sourceBuffer.updating) return;
        const item = remoteState.videoQueue.shift();
        remoteState.videoAppending = true;
        try {
            remoteState.sourceBuffer.appendBuffer(item.bytes);
        } catch (_) {
            remoteState.videoAppending = false;
            remoteRequestControlRefresh();
            return;
        }
        remoteState.videoAppending = false;
    }
}

function remoteEnqueueVideo(type, bytes) {
    remoteState.videoQueue.push({ type, bytes });
    // 积压过多：清空旧分片，要求主机重发 init + 后续分片重新对齐
    if (remoteState.videoQueue.length > 30) {
        remoteState.videoQueue.length = 0;
        remoteRequestControlRefresh();
    }
    remoteEnsureMediaSource();
    remoteDrainVideoQueue();
}

function remoteReceiveControlFrame(buffer) {
    if (remoteState.controlMode !== 'remote') return;
    if (!(buffer instanceof ArrayBuffer)) return;
    if (buffer.byteLength < 1) return;
    const view = new DataView(buffer);
    const type = view.getUint8(0);
    if (type === 0) { remoteHeartbeatTick(); return; }   // 心跳：主机画面没有更新
    if (buffer.byteLength <= 13) return;
    const x = view.getUint16(1, true);
    const y = view.getUint16(3, true);
    const w = view.getUint16(5, true);
    const h = view.getUint16(7, true);
    const frameW = view.getUint16(9, true);
    const frameH = view.getUint16(11, true);
    if (frameW && frameH) {
        if (remoteState.hostW !== frameW || remoteState.hostH !== frameH) {
            remoteState.hostW = frameW;
            remoteState.hostH = frameH;
            remoteFitStage();
            remoteLayoutControlSurface();
        }
    }
    // 1/2 = H.264 初始化段/分片（MSE 硬解）；3/4 = 整帧/局部 JPEG（离屏画布贴图兜底）
    if (type === 1 || type === 2) {
        remoteEnqueueVideo(type, buffer.slice(13));
    } else if (type === 3 || type === 4) {
        remoteEnqueueJpeg(type, x, y, w, h, frameW, frameH, buffer.slice(13));
    }
    // 初始化段（type 1）不是可显示帧，不计入帧率
    if (type !== 1) remoteControlTick();
}

const remoteControlDialog = document.createElement('div');
remoteControlDialog.id = 'remote-control-dialog';
remoteControlDialog.setAttribute('aria-hidden', 'true');
remoteControlDialog.innerHTML =
    '<div class="remote-control-card" role="dialog" aria-modal="true" aria-label="控制模式">' +
        '<div class="remote-control-title">控制模式</div>' +
        '<button type="button" data-mode="collaboration"><span>协同书写</span><small>多终端同时书写并同步笔迹</small></button>' +
        '<button type="button" data-mode="remote"><span>远程控制</span><small>查看主机实时画面，支持多指触控与连续滑动</small></button>' +
        '<div id="remote-control-hint">当前：协同书写</div>' +
        '<button type="button" id="remote-control-close">确认</button>' +
    '</div>';
remoteControlDialog.style.cssText = 'position:fixed;inset:0;z-index:2147483647;display:none;align-items:center;justify-content:center;background:rgba(0,0,0,.48);font-family:"HarmonyOS Sans SC Medium","Microsoft YaHei",sans-serif';
remoteControlDialog.addEventListener('pointerdown', event => event.stopPropagation());
remoteControlDialog.addEventListener('click', event => event.stopPropagation());
remoteRotateRoot.appendChild(remoteControlDialog);
const remoteControlCard = remoteControlDialog.firstElementChild;
remoteControlCard.style.cssText = 'box-sizing:border-box;width:340px;max-width:80%;padding:24px;border:1px solid rgba(255,255,255,.14);border-radius:20px;background:#172e25;color:#fff;box-shadow:0 18px 60px rgba(0,0,0,.35)';
remoteControlCard.querySelector('.remote-control-title').style.cssText = 'font-size:22px;text-align:center;margin-bottom:18px';
for (const button of remoteControlCard.querySelectorAll('button[data-mode]')) {
    button.style.cssText = 'display:flex;flex-direction:column;align-items:flex-start;gap:6px;width:100%;margin:10px 0;padding:15px 18px;border:1px solid rgba(255,255,255,.13);border-radius:14px;background:rgba(255,255,255,.06);color:#fff;text-align:left;cursor:pointer;font-family:inherit';
    button.querySelector('span').style.fontSize = '18px';
    button.querySelector('small').style.cssText = 'font-size:12px;opacity:.62;line-height:1.5';
    button.addEventListener('click', () => remoteSetControlMode(button.dataset.mode));
}
const remoteControlClose = remoteControlCard.querySelector('#remote-control-close');
remoteControlClose.style.cssText = 'display:block;width:100%;margin-top:14px;padding:11px;border:0;border-radius:12px;background:rgba(255,255,255,.12);color:#fff;font-family:inherit;font-size:16px;cursor:pointer';
remoteControlClose.addEventListener('click', () => {
    remoteControlDialog.style.display = 'none';
    remoteControlDialog.setAttribute('aria-hidden', 'true');
});
remoteControlCard.querySelector('#remote-control-hint').style.cssText = 'margin-top:14px;text-align:center;font-size:14px;opacity:.75';
function remoteUpdateControlMode() {
    const remoteMode = remoteState.controlMode === 'remote';
    remoteControlCard.querySelector('#remote-control-hint').textContent = remoteMode ? '当前：远程控制' : '当前：协同书写';
    for (const button of remoteControlCard.querySelectorAll('button[data-mode]')) {
        const selected = button.dataset.mode === remoteState.controlMode;
        button.style.borderColor = selected ? '#66d552' : 'rgba(255,255,255,.13)';
        button.style.background = selected ? 'rgba(102,213,82,.16)' : 'rgba(255,255,255,.06)';
    }
    remoteUpdateStatus();
}
function remoteResetVideoSink() {
    remoteState.videoQueue.length = 0;
    remoteState.videoAppending = false;
    remoteState.sourceBuffer = null;
    if (remoteState.mediaSource) {
        try { remoteState.mediaSource.close(); } catch (_) {}
        remoteState.mediaSource = null;
    }
    remoteState.msOpen = false;
    if (remoteState.videoEl) {
        remoteState.videoEl.removeAttribute('src');
        remoteState.videoEl.load();
    }
    remoteClearControlBuffer();
}

function remoteSetControlMode(mode) {
    const nextMode = mode === 'remote' ? 'remote' : 'collaboration';
    if (nextMode !== 'remote') {
        for (const [id, point] of remoteControlPointers) {
            remoteSend({ type: 'remoteTouch', id: String(id), phase: 'cancel', x: point.x, y: point.y });
        }
        remoteControlPointers.clear();
        remoteResetVideoSink();
    }
    remoteState.controlMode = nextMode;
    const remoteMode = remoteState.controlMode === 'remote';
    remoteState.controlFrameTimes.length = 0;
    remoteState.controlFps = null;
    remoteState.controlFpsUpdatedAt = 0;
    remoteState.controlQueue.length = 0;
    remoteState.controlRefreshAt = 0;
    document.body.classList.toggle('remote-control-active', remoteMode);
    remoteControlDialog.style.display = 'none';
    remoteControlDialog.setAttribute('aria-hidden', 'true');
    remoteSend({ type: 'controlMode', mode: remoteState.controlMode });
    if (remoteMode) {
        remoteFitStage();
        remoteLayoutControlSurface();
    } else {
        remoteSend({ type: 'hello' });
        handleResize();
    }
    remoteUpdateControlMode();
}
remoteUpdateControlMode();

const remoteStatus = document.createElement('button');
remoteStatus.id = 'remote-status';
remoteStatus.type = 'button';
remoteStatus.title = '连接延迟；远程控制模式下点击选择模式';
remoteStatus.addEventListener('click', event => {
    if (remoteState.controlMode !== 'remote') return;
    event.preventDefault();
    event.stopPropagation();
    remoteControlDialog.style.display = 'flex';
    remoteControlDialog.setAttribute('aria-hidden', 'false');
    remoteUpdateControlMode();
});
remoteUpdateStatus();
remoteRotateRoot.appendChild(remoteStatus);
window.addEventListener('orientationchange', () => setTimeout(handleResize, 120));

remoteFitStage();
state.megaEraserEnabled = false;
init();
handleResize();
if (state.canvas) {
    state.canvas.addEventListener('pointerdown', remotePointerStart);
    window.addEventListener('pointermove', remotePointerMove, { passive: false });
    window.addEventListener('pointerup', e => remotePointerEnd(e, false));
    window.addEventListener('pointercancel', e => remotePointerEnd(e, true));
}
remoteConnect();
