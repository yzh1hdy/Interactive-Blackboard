// 热点协同展台：相册列表、照片查看、视图状态与图片上传。
// 相册文件与当前照片的权威状态都在主机端，本文件只负责界面与 WebSocket 通信。
(function () {
    const cameraToolbar = document.getElementById('cameraToolbar');
    const albumPanel = document.getElementById('albumPanel');
    const albumListEl = document.getElementById('albumList');
    const photoView = document.getElementById('album-photo-view');
    const uploadInput = document.getElementById('photoUploadInput');

    // 相册照片缓存：[{name, label, url}]，由主机 photoList 下发，按时间升序，最新在最后
    let photos = [];
    let panelOpen = false;
    let waitingForUploadResult = false;
    let enterClipTimer = null;

    state.albumViewing = false;

    function getPhotoThumbUrl(p) {
        return (p && (p.thumbUrl || p.thumbnailUrl || p.url)) || '';
    }

    // 大图预览始终选择原图/最高分辨率版本；只有宿主未来单独提供缩略图时，
    // 列表才使用缩略图，避免预览放大时受到缩略图分辨率限制。
    function getPhotoFullUrl(p) {
        return (p && (p.fullUrl || p.originalUrl || p.url)) || '';
    }

    function sendToHost(obj) {
        if (typeof remoteSend === 'function') remoteSend(obj);
    }
    function requestPhotoList() {
        sendToHost({ type: 'photoList' });
    }

    // 照片显示容器与协同舞台矩形严格一致（自动旋转后舞台是「逻辑横屏」坐标系，
    // window.innerWidth/innerHeight 是物理竖屏尺寸，不能用来定位）。
    // photoView 以 object-fit: contain 填满，竖照/横照都完整显示，不再做 CSS 旋转。
    function applyAlbumPhotoLayout() {
        if (!state.albumViewing || !photoView.classList.contains('show')) return false;

        const stage = (typeof remoteState !== 'undefined' && remoteState.rect)
            ? remoteState.rect
            : { x: 0, y: 0, width: window.innerWidth, height: window.innerHeight };
        const rect = {
            x: stage.x || 0, y: stage.y || 0,
            width: Math.max(1, stage.width || 1), height: Math.max(1, stage.height || 1)
        };

        videoWrap.style.left = rect.x + 'px';
        videoWrap.style.top = rect.y + 'px';
        videoWrap.style.width = rect.width + 'px';
        videoWrap.style.height = rect.height + 'px';

        photoView.style.width = rect.width + 'px';
        photoView.style.height = rect.height + 'px';
        photoView.style.transform = 'translate(-50%, -50%)';
        photoView.style.objectFit = 'contain';
        photoView.style.objectPosition = 'center center';

        state.videoRect = rect;
        return true;
    }

    function createAlbumItem(p) {
        const item = document.createElement('button');
        item.className = 'album-item';
        item.dataset.name = p.name;
        const thumb = document.createElement('img');
        thumb.className = 'album-thumb';
        thumb.src = getPhotoThumbUrl(p);
        thumb.alt = '';
        thumb.decoding = 'async';
        // 相册项直接用主机原图；懒加载避免打开面板时并发拉取全部大图拖垮热点 HTTP 服务。
        thumb.loading = 'lazy';
        thumb.draggable = false;
        thumb.onerror = function () { thumb.alt = '图片加载失败'; };
        const time = document.createElement('span');
        time.className = 'album-time';
        time.textContent = p.label || p.name;
        item.appendChild(thumb);
        item.appendChild(time);
        item.onclick = function () { showAlbumPhoto(p); };
        return item;
    }

    // 只刷新选中高亮，不重建列表、不滚动。用于点击照片 / 切回相机等场景，
    // 避免列表位置被强制翻到底部。
    function updateAlbumSelection() {
        const current = state.albumViewing ? photoView.getAttribute('src') : null;
        albumListEl.querySelectorAll('.album-item').forEach(function (el) {
            const selected = !!current && !!el.dataset.name && photos.some(function (p) {
                return p.name === el.dataset.name && getPhotoFullUrl(p) === current;
            });
            el.classList.toggle('selected', selected);
        });
    }

    // scrollToBottom 为 true 时才滚动到底部；新增照片等场景传 false 以保持当前位置。
    function renderAlbumList(animate, scrollToBottom) {
        const previousTops = new Map();
        albumListEl.querySelectorAll('.album-item').forEach(function (el) {
            previousTops.set(el.dataset.name, el.getBoundingClientRect().top);
        });

        if (!photos.length) {
            albumListEl.innerHTML = '';
            const empty = document.createElement('div');
            empty.className = 'album-empty';
            empty.textContent = '暂时没有照片喵~';
            albumListEl.appendChild(empty);
            return;
        }
        const oldEmpty = albumListEl.querySelector('.album-empty');
        if (oldEmpty) oldEmpty.remove();

        const wantedNames = new Set(photos.map(function (p) { return p.name; }));
        Array.from(albumListEl.querySelectorAll('.album-item')).forEach(function (el) {
            if (!wantedNames.has(el.dataset.name)) el.remove();
        });

        photos.forEach(function (p) {
            let item = albumListEl.querySelector('.album-item[data-name="' + CSS.escape(p.name) + '"]');
            if (!item) {
                item = createAlbumItem(p);
                albumListEl.appendChild(item);
            }
            item.classList.toggle('selected',
                state.albumViewing && photoView.getAttribute('src') === getPhotoFullUrl(p));
        });

        if (!animate) {
            if (scrollToBottom) scrollListToBottom();
            return;
        }

        const animationOptions = {
            duration: 380,
            easing: 'cubic-bezier(0.22, 1, 0.36, 1)',
            composite: 'replace'
        };

        // 入场动画期间，列表项的 translateY 位移会临时撑大可滚动区域，
        // 导致右侧滚动条指示错位（长列表同样受影响）。动画期间统一裁掉
        // 临时溢出，动画结束后恢复滚动；仅需要贴底时才在动画前后贴底。
        clearTimeout(enterClipTimer);
        albumListEl.classList.add('enter-clipping');
        if (scrollToBottom) scrollListToBottom();
        enterClipTimer = setTimeout(function () {
            albumListEl.classList.remove('enter-clipping');
            if (scrollToBottom) scrollListToBottom();
        }, animationOptions.duration + 20);

        albumListEl.querySelectorAll('.album-item').forEach(function (el) {
            const oldTop = previousTops.get(el.dataset.name);
            if (oldTop == null) {
                // 新照片从列表下方完整滑入，距离包含自身高度和列表间距。
                const enterDistance = el.offsetHeight + 12;
                el.animate([
                    { transform: 'translateY(' + enterDistance + 'px)', opacity: 0 },
                    { transform: 'translateY(0)', opacity: 1 }
                ], animationOptions);
            } else {
                const delta = oldTop - el.getBoundingClientRect().top;
                if (Math.abs(delta) > 1) {
                    el.animate([
                        { transform: 'translateY(' + delta + 'px)' },
                        { transform: 'translateY(0)' }
                    ], animationOptions);
                }
            }
        });
    }

    // 自动旋转发生在触屏竖屏；此时 html/body 的 touch-action:none 会让浏览器
    // 完全不接管手势滚动，相册列表因此「翻不动」。这里按物理位移 -> 逻辑位移
    // 手动驱动 scrollTop：旋转 90° 后手指的物理横向移动才是列表的纵向滚动。
    // 拖动带少量阻尼，松手后按末速度做一段短惯性滑行，避免一松手就停。
    const ALBUM_DRAG_DAMPING = 0.9;
    const ALBUM_FRICTION = 0.92;
    const ALBUM_MAX_FLING = 32;
    let albumDrag = null;
    let suppressAlbumClick = 0;
    let albumVelocity = 0;      // px / 帧（逻辑 y）
    let albumLastTime = 0;
    let albumInertiaRaf = 0;

    function stopAlbumInertia() {
        if (albumInertiaRaf) { cancelAnimationFrame(albumInertiaRaf); albumInertiaRaf = 0; }
        albumVelocity = 0;
    }
    function albumClampScroll(v) {
        const max = Math.max(0, albumListEl.scrollHeight - albumListEl.clientHeight);
        return Math.max(0, Math.min(max, v));
    }
    function albumInertiaStep() {
        albumInertiaRaf = 0;
        albumVelocity *= ALBUM_FRICTION;
        if (Math.abs(albumVelocity) < 0.4) { albumVelocity = 0; return; }
        const before = albumListEl.scrollTop;
        albumListEl.scrollTop = albumClampScroll(before + albumVelocity);
        if (albumListEl.scrollTop === before) { albumVelocity = 0; return; }
        albumInertiaRaf = requestAnimationFrame(albumInertiaStep);
    }
    function startAlbumInertia() {
        // 松手前已停顿则不滑行；限制最大速度避免长列表飞过头。
        if (performance.now() - albumLastTime > 90) albumVelocity = 0;
        albumVelocity = Math.max(-ALBUM_MAX_FLING, Math.min(ALBUM_MAX_FLING, albumVelocity));
        if (Math.abs(albumVelocity) >= 1 && !albumInertiaRaf) {
            albumInertiaRaf = requestAnimationFrame(albumInertiaStep);
        }
    }
    function albumLogicalDelta(dx, dy) {
        return (typeof remoteLocalDelta === 'function') ? remoteLocalDelta(dx, dy) : [dx, dy];
    }
    function scrollListToBottom() {
        stopAlbumInertia();
        albumListEl.scrollTop = albumListEl.scrollHeight;
    }
    albumListEl.addEventListener('pointerdown', function (e) {
        if (e.pointerType === 'mouse' && e.button !== 0) return;
        stopAlbumInertia();
        albumLastTime = 0;
        albumDrag = { id: e.pointerId, x: e.clientX, y: e.clientY, moved: false };
    });
    albumListEl.addEventListener('pointermove', function (e) {
        if (!albumDrag || e.pointerId !== albumDrag.id) return;
        const dx = e.clientX - albumDrag.x;
        const dy = e.clientY - albumDrag.y;
        albumDrag.x = e.clientX; albumDrag.y = e.clientY;
        if (Math.abs(dx) + Math.abs(dy) > 2) albumDrag.moved = true;
        const now = performance.now();
        const dt = albumLastTime ? Math.max(8, Math.min(64, now - albumLastTime)) : 16.7;
        albumLastTime = now;
        const step = -albumLogicalDelta(dx, dy)[1] * ALBUM_DRAG_DAMPING;
        albumListEl.scrollTop = albumClampScroll(albumListEl.scrollTop - step);
        // 归一化到一帧并做平滑，作为松手时的初速度。
        albumVelocity = albumVelocity * 0.6 + (step * (16.7 / dt)) * 0.4;
        e.preventDefault();
        e.stopPropagation();
    });
    function endAlbumDrag(e) {
        if (!albumDrag || e.pointerId !== albumDrag.id) return;
        if (albumDrag.moved) suppressAlbumClick = performance.now() + 350;
        albumDrag = null;
        startAlbumInertia();
    }
    albumListEl.addEventListener('pointerup', endAlbumDrag);
    albumListEl.addEventListener('pointercancel', endAlbumDrag);
    albumListEl.addEventListener('click', function (e) {
        if (performance.now() < suppressAlbumClick) {
            e.preventDefault(); e.stopPropagation();
            suppressAlbumClick = 0;
        }
    }, true);
    albumListEl.addEventListener('wheel', function (e) {
        const d = albumLogicalDelta(e.deltaX, e.deltaY);
        if (!d[1]) return;
        stopAlbumInertia();
        albumListEl.scrollTop = albumClampScroll(albumListEl.scrollTop + d[1]);
        e.preventDefault();
        e.stopPropagation();
    }, { passive: false });

    function openAlbumPanel() {
        panelOpen = true;
        albumPanel.classList.add('show');
        requestPhotoList();
        renderAlbumList(false, true);
    }
    function closeAlbumPanel() {
        panelOpen = false;
        albumPanel.classList.remove('show');
    }
    function toggleAlbumPanel() {
        if (panelOpen) closeAlbumPanel();
        else openAlbumPanel();
    }

    // 按单位变换清空整块位图，再复位笔画数据；不依赖画布当前缩放/平移，放大平移后也能清干净。
    function resetCanvasNow() {
        if (state.ctx && state.canvas) {
            state.ctx.save();
            state.ctx.setTransform(1, 0, 0, 1, 0, 0);
            state.ctx.clearRect(0, 0, state.canvas.width, state.canvas.height);
            state.ctx.restore();
        }
        state.strokes = [];
        state.undoStack = [];
        state.erasingNow = new Set();
        if (state.pages && typeof state.currentPage === 'number') {
            state.pages[state.currentPage] = null;
        }
    }

    // 视频切到图片：重置画布并走完整布局管线，保证照片方向与视频旋转不同时笔迹不错位。
    function showAlbumPhotoLocal(p) {
        const fullUrl = getPhotoFullUrl(p);
        if (!fullUrl) return;

        state.albumViewing = true;
        photoView.classList.add('show');
        photoView.dataset.name = p.name || '';
        photoView.loading = 'eager';
        photoView.decoding = 'sync';
        if ('fetchPriority' in photoView) photoView.fetchPriority = 'high';
        const onLoad = function () {
            photoView.removeEventListener('load', onLoad);
            console.info('相册原图已加载:', photoView.naturalWidth + '×' + photoView.naturalHeight);
            if (typeof syncVideoLayout === 'function') syncVideoLayout();
        };
        photoView.addEventListener('load', onLoad);
        photoView.src = fullUrl;
        videoBackground.style.visibility = 'hidden';
        resetCanvasNow();
        if (typeof syncVideoLayout === 'function') syncVideoLayout();
        updateAlbumSelection();
    }

    // 点击相册项：本地立即预览，同时通知主机切换到同一张照片并保持批注同步。
    function showAlbumPhoto(p) {
        sendToHost({ type: 'photoSelect', name: p.name || '' });
        showAlbumPhotoLocal(p);
    }

    // 由主机快照驱动（主机端返回相机、清空相册或切换照片时调用），不再反向通知主机。
    function returnToCamera(closePanel) {
        if (!state.albumViewing && !photoView.classList.contains('show')) return;
        state.albumViewing = false;
        photoView.classList.remove('show');
        photoView.removeAttribute('src');
        photoView.removeAttribute('data-name');
        videoBackground.style.visibility = 'hidden';
        if (typeof syncVideoLayout === 'function') syncVideoLayout();
        resetCanvasNow();
        updateAlbumSelection();
        if (closePanel !== false) closeAlbumPanel();
    }

    function clearAlbum() {
        sendToHost({ type: 'albumClear' });
    }

    function positionCameraToolbar() {
        if (!cameraToolbar.classList.contains('show')) return;
        // 小工具栏固定在页面（旋转根）最左下角，不再跟随主工具栏。
        // left/bottom 直接处于旋转根的逻辑坐标系，避开 getBoundingClientRect
        // 混入旋转/zoom 造成的错位，也无需随舞台尺寸反复换算。
        cameraToolbar.style.left = '8px';
        cameraToolbar.style.bottom = '8px';
    }

    // ---------- 协同展台 UI 状态 ----------

    function enterStageUI() {
        state.videoBackgroundEnabled = true;
        state.videoRotation = 0;
        state.videoAspect = 16 / 9;
        state.videoStream = null;
        videoBackground.srcObject = null;
        videoBackground.style.visibility = 'hidden';
        videoWrap.classList.add('active');
        document.body.classList.add('video-active', 'remote-stage-active');
        const switchEl = document.getElementById('videoToggleSwitch');
        if (switchEl) switchEl.classList.add('active');
        const statusEl = document.getElementById('videoStatus');
        if (statusEl) statusEl.textContent = '协同展台（不开启摄像头）';
        if (typeof exitDoublePageMode === 'function') exitDoublePageMode();
        if (typeof setPenColor === 'function') setPenColor('#ff1000', findColorBtn('#ff1000'));
        state.videoView = { scale: 1, tx: 0, ty: 0 };
        if (typeof syncVideoLayout === 'function') syncVideoLayout();
        cameraToolbar.classList.add('show');
        // 展台下两个工具栏改用更小的缩放比，切换后必须重排舞台与工具栏定位。
        if (typeof remoteFitStage === 'function') remoteFitStage();
        positionCameraToolbar();
        requestPhotoList();
    }

    function exitStageUI() {
        closeAlbumPanel();
        returnToCamera(false);
        state.videoBackgroundEnabled = false;
        state.albumViewing = false;
        photoView.classList.remove('show');
        photoView.removeAttribute('src');
        videoBackground.srcObject = null;
        videoBackground.style.visibility = '';
        videoWrap.classList.remove('active');
        videoWrap.style.transform = '';
        document.body.classList.remove('video-active', 'remote-stage-active');
        cameraToolbar.classList.remove('show');
        const switchEl = document.getElementById('videoToggleSwitch');
        if (switchEl) switchEl.classList.remove('active');
        const statusEl = document.getElementById('videoStatus');
        if (statusEl) statusEl.textContent = '摄像头已关闭';
        state.videoView = { scale: 1, tx: 0, ty: 0 };
        if (typeof setPenColor === 'function') setPenColor('#ffffff', findColorBtn('#ffffff'));
        if (typeof syncVideoLayout === 'function') syncVideoLayout();
        if (typeof remoteFitStage === 'function') remoteFitStage();
    }

    // 主机快照中的展台字段：开关、当前照片、视图缩放平移。
    window.onRemoteStageSnapshot = function (m) {
        const stageOn = !!m.videoActive && !!m.albumOnly;
        if (stageOn && !state.videoBackgroundEnabled) enterStageUI();
        else if (!stageOn && state.videoBackgroundEnabled) exitStageUI();
        if (typeof window.remoteUpdateStageButton === 'function') remoteUpdateStageButton(stageOn);
        if (!stageOn) return;

        const wanted = m.photoName || '';
        const current = state.albumViewing ? (photoView.dataset.name || '') : '';
        if (wanted !== current) {
            if (wanted) {
                const known = photos.find(function (p) { return p.name === wanted; });
                const url = '/album/' + encodeURIComponent(wanted);
                showAlbumPhotoLocal(known || { name: wanted, url: url, fullUrl: url });
            } else {
                returnToCamera(false);
            }
        }
        if (typeof window.remoteApplyStageView === 'function') remoteApplyStageView(m);
    };

    // 主机下发的完整相册列表（含网页端上传成功后自动展开面板）。
    window.onRemotePhotoList = function (msg) {
        // 仅新增场景播放列表动画，避免首次打开面板时所有项一起出现
        const existingItemCount = albumListEl.querySelectorAll('.album-item').length;
        const animateAddition = panelOpen && existingItemCount > 0;

        const uploaded = waitingForUploadResult;
        photos = Array.isArray(msg.photos) ? msg.photos : [];
        waitingForUploadResult = false;
        renderAlbumList(animateAddition, true);

        if (uploaded && photos.length > 0 && !panelOpen && state.videoBackgroundEnabled) {
            openAlbumPanel();
        }
        if (photos.length === 0 && state.albumViewing) {
            returnToCamera(false);
        }
    };

    // ---------- 本机照片上传到主机相册 ----------

    const MAX_UPLOAD_BYTES = 8 * 1024 * 1024;      // 单张压缩后上限
    const MAX_UPLOAD_EDGE = 3000;                  // 压缩后最长边
    const DIRECT_UPLOAD_BYTES = 3 * 1024 * 1024;   // 小图且格式受支持时原样上传
    const UPLOAD_ACK_TIMEOUT = 30000;
    const UPLOAD_MAX_RETRY = 2;
    let uploadQueue = [];
    let uploadBusy = false;
    let uploadCurrent = null;
    let uploadTotal = 0;
    let uploadIndex = 0;
    let uploadToast = null;
    let uploadToastTimer = 0;

    // 上传结果必须对用户可见；静默失败是「部分图片无法上传且原因不明」的根源之一。
    function showUploadStatus(text, isError) {
        if (!uploadToast) {
            uploadToast = document.createElement('div');
            uploadToast.id = 'uploadToast';
            (document.getElementById('remote-rotate-root') || document.body).appendChild(uploadToast);
        }
        uploadToast.textContent = text;
        uploadToast.classList.toggle('error', !!isError);
        uploadToast.classList.add('show');
        clearTimeout(uploadToastTimer);
        uploadToastTimer = setTimeout(function () {
            uploadToast.classList.remove('show');
        }, isError ? 5000 : 2200);
        if (isError) console.warn(text);
    }

    function pad(n, len) { return String(n).padStart(len || 2, '0'); }
    function makeUploadName(index, ext) {
        const d = new Date();
        return 'photo_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) + '_' +
            pad(d.getHours()) + pad(d.getMinutes()) + pad(d.getSeconds()) + '_' +
            pad(d.getMilliseconds(), 3) + '_' + index + '_' + Math.floor(Math.random() * 1000000) + ext;
    }
    function uploadExt(file) {
        const name = (file.name || '').toLowerCase();
        const dot = name.lastIndexOf('.');
        const ext = dot >= 0 ? name.slice(dot) : '';
        if (ext === '.jpg' || ext === '.jpeg' || ext === '.png' || ext === '.bmp') return ext;
        return '';
    }
    async function readFileBytes(file) {
        if (file.arrayBuffer) return new Uint8Array(await file.arrayBuffer());
        return await new Promise(function (resolve, reject) {
            const reader = new FileReader();
            reader.onload = function () { resolve(new Uint8Array(reader.result)); };
            reader.onerror = reject;
            reader.readAsArrayBuffer(file);
        });
    }
    function dataUrlToBytes(dataUrl) {
        const bin = atob(dataUrl.split(',')[1]);
        const out = new Uint8Array(bin.length);
        for (let i = 0; i < bin.length; ++i) out[i] = bin.charCodeAt(i);
        return out;
    }
    function loadImage(bytes, type) {
        const blob = new Blob([bytes], { type: type || 'image/*' });
        const url = URL.createObjectURL(blob);
        return new Promise(function (resolve, reject) {
            const img = new Image();
            img.onload = function () { resolve({ img: img, url: url }); };
            img.onerror = function () { URL.revokeObjectURL(url); reject(new Error('decode-failed')); };
            img.src = url;
        });
    }
    // 统一在浏览器端解码校验：损坏或浏览器不支持的图片直接给出明确原因；
    // 大图 / 非主机支持格式一律重采样为质量可控的 JPEG，避免超大帧与魔数误判。
    async function normalizeUpload(file) {
        if (file.__normalized) return file.__normalized;
        const bytes = await readFileBytes(file);
        if (!bytes || !bytes.length) throw new Error('empty-file');
        const ext = uploadExt(file);
        const supported = !!ext;
        const needConvert = !supported || bytes.length > DIRECT_UPLOAD_BYTES;
        let loaded = null;
        try {
            loaded = await loadImage(bytes, file.type);
        } catch (err) {
            if (!supported) {
                // 浏览器不认识的格式（HEIC 等）：换通用类型再解码一次，
                // 仍失败就给出明确原因，不再静默丢弃。
                try { loaded = await loadImage(bytes, ''); }
                catch (err2) { throw new Error('浏览器无法解码该图片'); }
            } else {
                // 主机支持的格式但浏览器无法解码时，仍按原始字节交给主机校验。
                const direct = { bytes: bytes, ext: ext };
                file.__normalized = direct;
                return direct;
            }
        }
        const img = loaded.img;
        const w = img.naturalWidth || 1, h = img.naturalHeight || 1;
        if (supported && !needConvert && Math.max(w, h) <= MAX_UPLOAD_EDGE) {
            URL.revokeObjectURL(loaded.url);
            const direct = { bytes: bytes, ext: ext };
            file.__normalized = direct;
            return direct;
        }
        const scale = Math.min(1, MAX_UPLOAD_EDGE / Math.max(w, h));
        const canvas = document.createElement('canvas');
        canvas.width = Math.max(1, Math.round(w * scale));
        canvas.height = Math.max(1, Math.round(h * scale));
        const ctx = canvas.getContext('2d');
        ctx.fillStyle = '#ffffff'; // 透明 PNG/WebP 转 JPEG 时避免出现黑底
        ctx.fillRect(0, 0, canvas.width, canvas.height);
        ctx.drawImage(img, 0, 0, canvas.width, canvas.height);
        URL.revokeObjectURL(loaded.url);
        let quality = 0.92;
        let out = dataUrlToBytes(canvas.toDataURL('image/jpeg', quality));
        while (out.length > MAX_UPLOAD_BYTES && quality > 0.5) {
            quality = Math.max(0.5, quality - 0.12);
            out = dataUrlToBytes(canvas.toDataURL('image/jpeg', quality));
        }
        if (out.length > MAX_UPLOAD_BYTES) {
            const k = Math.sqrt(MAX_UPLOAD_BYTES / out.length) * 0.9;
            const small = document.createElement('canvas');
            small.width = Math.max(1, Math.round(canvas.width * k));
            small.height = Math.max(1, Math.round(canvas.height * k));
            small.getContext('2d').drawImage(canvas, 0, 0, small.width, small.height);
            out = dataUrlToBytes(small.toDataURL('image/jpeg', 0.82));
        }
        const result = { bytes: out, ext: '.jpg' };
        file.__normalized = result;
        return result;
    }
    function sendAndWaitAck(name, bytes) {
        return new Promise(function (resolve) {
            const entry = { name: name, resolve: resolve, timer: 0 };
            uploadCurrent = entry;
            entry.timer = setTimeout(function () {
                if (uploadCurrent === entry) { uploadCurrent = null; resolve(false); }
            }, UPLOAD_ACK_TIMEOUT);
            if (typeof window.remoteSendPhoto !== 'function' || !window.remoteSendPhoto(name, bytes)) {
                clearTimeout(entry.timer);
                if (uploadCurrent === entry) uploadCurrent = null;
                resolve(false);
            }
        });
    }
    // 主机对每次上传回执；只有收到 ok 才认定成功，超时或拒绝都会重试。
    window.onRemotePhotoAck = function (msg) {
        const entry = uploadCurrent;
        if (!entry || !msg || msg.name !== entry.name) return;
        clearTimeout(entry.timer);
        uploadCurrent = null;
        if (!msg.ok) showUploadStatus('主机未接受：' + (msg.reason || '未知原因'), true);
        entry.resolve(!!msg.ok);
    };
    // WebSocket 断开时立即结束当前上传并进入重试，不必等 ack 超时。
    window.onRemoteUploadLost = function () {
        const entry = uploadCurrent;
        if (!entry) return;
        clearTimeout(entry.timer);
        uploadCurrent = null;
        entry.resolve(false);
    };
    async function uploadWithRetry(file) {
        uploadIndex++;
        let lastError = '';
        for (let attempt = 0; attempt <= UPLOAD_MAX_RETRY; ++attempt) {
            try {
                const normalized = await normalizeUpload(file);
                if (!normalized.bytes.length || normalized.bytes.length > MAX_UPLOAD_BYTES) {
                    throw new Error('图片过大');
                }
                showUploadStatus('正在上传 ' + uploadIndex + '/' + uploadTotal + '：' + (file.name || '图片'));
                const name = makeUploadName(uploadIndex, normalized.ext);
                if (await sendAndWaitAck(name, normalized.bytes)) {
                    waitingForUploadResult = true;
                    showUploadStatus('已上传 ' + uploadIndex + '/' + uploadTotal);
                    return true;
                }
                lastError = '无回执';
            } catch (err) {
                lastError = (err && err.message) || String(err);
                console.warn('上传图片失败:', err);
            }
            if (attempt < UPLOAD_MAX_RETRY) {
                showUploadStatus('上传未成功，正在重试…', true);
                // 断线重连约需 1.2s，给连接恢复留时间再发下一轮。
                await new Promise(function (r) { setTimeout(r, 1600); });
            }
        }
        showUploadStatus('上传失败：' + (file.name || '图片') +
            (lastError ? '（' + lastError + '）' : ''), true);
        return false;
    }
    async function processUploadQueue() {
        if (uploadBusy) return;
        uploadBusy = true;
        while (uploadQueue.length) {
            const file = uploadQueue.shift();
            try { await uploadWithRetry(file); } catch (err) { console.warn(err); }
        }
        uploadBusy = false;
        uploadTotal = 0;
        uploadIndex = 0;
    }
    function uploadPhotoToHost() {
        if (!uploadInput) return;
        uploadInput.value = '';
        uploadInput.click();
    }
    if (uploadInput) {
        uploadInput.addEventListener('change', function () {
            const files = Array.from(uploadInput.files || []).filter(function (f) {
                return f && (f.size > 0 || (f.type || '').indexOf('image/') === 0);
            });
            uploadInput.value = '';
            if (!files.length) return;
            // 串行上传：同一时刻只有一帧在途，避免多张大图挤爆 WebSocket 缓冲与主机内存。
            for (const file of files) uploadQueue.push(file);
            uploadTotal += files.length;
            processUploadQueue();
        });
    }

    window.onVideoModeEntered = function () {
        cameraToolbar.classList.add('show');
        positionCameraToolbar();
        requestPhotoList();
    };
    window.onVideoModeExited = function () {
        if (state.switchingCamera) return;
        closeAlbumPanel();
        state.albumViewing = false;
        photoView.classList.remove('show');
        photoView.removeAttribute('src');
        videoBackground.style.visibility = '';
        cameraToolbar.classList.remove('show');
    };

    window.capturePhoto = uploadPhotoToHost;
    window.uploadPhotoToHost = uploadPhotoToHost;
    window.toggleAlbumPanel = toggleAlbumPanel;
    window.returnToCamera = returnToCamera;
    window.clearAlbum = clearAlbum;
    window.applyAlbumPhotoLayout = applyAlbumPhotoLayout;

    window.addEventListener('resize', function () {
        positionCameraToolbar();
    });
    window.addEventListener('load', function () {
        positionCameraToolbar();
    });
})();
