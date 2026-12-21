// SPDX-License-Identifier: GPL-2.0-or-later
// Drawing on an HTML page where it is shown (thoughts-server protocol/document-feedback.md §10.1).
//
// The body of a function that Thoughts runs in the page: in a live page's isolated script world, as
// selection.js, and in an embedded page next to the viewer. Its one argument, argsJson, is
// {"name": what to do, "args": {...}}. It returns JSON: {"ok": true, ...} or {"ok": false, "error": …}.
// The first "start" makes the drawing layer of the document shown; it is kept in globalThis of the
// script world it runs in until "stop", or until the page goes.
//
// The layer is one element over the whole document, not only what is on screen. Strokes are kept in
// document coordinates (CSS pixels from the document's top left), so the page scrolls
// under the pencil as usual (a wheel, a trackpad, the scroll bars, the keyboard) and a stroke stays on
// what it was drawn on. A press draws, or with the eraser removes each whole stroke the drag touches.
// ⌘Z or Ctrl+Z takes back the last change; Escape drops the drawing (as Cancel). The page's scripts
// see only the layer's element: what is in it is in a closed shadow root.
//
// Calls:
//   start {strokes: [{points: [[x, y], …], colour, shown}], pen: {colour, shown, eraser},
//          maximumStrokes, maximumPoints, scrollTo: [x, y],
//          picture: {png: base64, pixels: [width, height], place: [x, y, width, height]}}
//     With a picture (a drawing made on an earlier version of the page, or before its place was
//     kept), the picture is laid on the page at its place (else where the page is scrolled to, as
//     large as it was on screen), the strokes' points are 0..1 of the picture, and new strokes
//     stay on it.
//   pen {colour ("#rrggbb", empty for the pencil's own), shown (the colour drawn), eraser}
//   state -> {revision, count, undo, changed, full}; {dropped: true, count: 0} once Escape dropped it
//   undo, clear
//   strokes -> {strokes: [{points, colour}], page: [width, height], view: [x, y, width, height], ratio,
//               picture: [x, y, width, height] where the picture lies, with one}
//   hide {hidden}: takes the layer off the page while a picture of the page is taken, and back
//   stop: removes the layer
const request = JSON.parse(argsJson || '{}');
const KEY = '__thoughtsPageDrawing';

const make = () => {
    const doc = document;
    const svgNS = 'http://www.w3.org/2000/svg';
    // How far from the pointer the eraser reaches, as on the PDF.
    const eraserRadius = 8;
    const s = {
        host: null,
        svg: null,
        picture: null,
        strokes: [],
        initial: '[]',
        history: [],
        pen: {colour: '', shown: '#1565c0', eraser: false},
        revision: 0,
        changed: false,
        changedAt: 0,
        full: false,
        maximumStrokes: 200,
        maximumPoints: 5000,
        current: null,
        currentPath: null,
        pointer: null,
        eraserAt: null,
        beforeErasing: null,
        page: [0, 0],
        origin: [0, 0],
        observer: null,
        timer: 0,
        frame: 0,
        listeners: [],
        // Escape took the layer away (until the next start).
        dropped: false,
    };
    const important = (element, styles) => {
        for (const [name, value] of Object.entries(styles)) element.style.setProperty(name, value, 'important');
    };
    const listen = (target, type, handler, options) => {
        target.addEventListener(type, handler, options);
        s.listeners.push(() => target.removeEventListener(type, handler, options));
    };
    const width = () => Math.max(1.5, (doc.documentElement.clientWidth || 800) * 0.0025);
    const round = (value) => Math.round(value * 100) / 100;
    const plain = (strokes) => strokes.map((stroke) => ({points: stroke.points, colour: stroke.colour || ''}));

    // --- Where the document is, and how large ----------------------------------------------------
    const measure = () => {
        if (!s.host || s.pointer !== null) return;
        const root = doc.documentElement;
        const body = doc.body;
        // Without the layer, which would keep the document as large as it was.
        important(s.host, {width: '0px', height: '0px'});
        const w = Math.max(root.scrollWidth, body ? body.scrollWidth : 0, root.clientWidth);
        const h = Math.max(root.scrollHeight, body ? body.scrollHeight : 0, root.clientHeight);
        const box = s.host.getBoundingClientRect();
        s.origin = [box.left + window.scrollX, box.top + window.scrollY];
        s.page = [w, h];
        important(s.host, {width: w - s.origin[0] + 'px', height: h - s.origin[1] + 'px'});
        s.svg.setAttribute('width', String(Math.max(1, w - s.origin[0])));
        s.svg.setAttribute('height', String(Math.max(1, h - s.origin[1])));
        s.svg.setAttribute('viewBox', [s.origin[0], s.origin[1], Math.max(1, w - s.origin[0]), Math.max(1, h - s.origin[1])].join(' '));
        if (s.picture) {
            const at = s.picture.at;
            important(s.picture.canvas, {left: at.x - s.origin[0] + 'px', top: at.y - s.origin[1] + 'px'});
        }
    };
    const measureSoon = () => {
        if (s.frame) return;
        s.frame = requestAnimationFrame(() => {
            s.frame = 0;
            measure();
        });
    };

    // --- Strokes ---------------------------------------------------------------------------------
    const pathOf = (points) => {
        if (!points.length) return '';
        const [first, ...rest] = points;
        // One point is a dot.
        if (!rest.length) return 'M' + first[0] + ' ' + first[1] + 'l0.01 0';
        return 'M' + first[0] + ' ' + first[1] + rest.map((point) => 'L' + point[0] + ' ' + point[1]).join('');
    };
    const newPath = (stroke) => {
        const path = doc.createElementNS(svgNS, 'path');
        path.setAttribute('fill', 'none');
        path.setAttribute('stroke', stroke.shown || s.pen.shown);
        path.setAttribute('stroke-width', String(width()));
        path.setAttribute('stroke-linecap', 'round');
        path.setAttribute('stroke-linejoin', 'round');
        path.setAttribute('d', pathOf(stroke.points));
        return path;
    };
    const render = () => {
        if (!s.svg) return;
        while (s.svg.firstChild) s.svg.firstChild.remove();
        for (const stroke of s.strokes) s.svg.appendChild(newPath(stroke));
        s.currentPath = null;
        if (s.current) {
            s.currentPath = newPath(s.current);
            s.svg.appendChild(s.currentPath);
        }
    };
    const changedNow = () => {
        s.revision += 1;
        s.changedAt = -1;
    };
    // Where the pointer is in the document: what is on screen plus how far the page is scrolled
    // (WebKit's pageX leaves the scroll out of events a page makes itself).
    const onPage = (event) => [event.clientX + window.scrollX, event.clientY + window.scrollY];
    // A point of the pointer, on the picture when there is one.
    const pointOf = (event) => {
        let [x, y] = onPage(event);
        if (s.picture) {
            const at = s.picture.at;
            x = Math.min(at.x + at.width, Math.max(at.x, x));
            y = Math.min(at.y + at.height, Math.max(at.y, y));
        }
        return [round(x), round(y)];
    };
    const onPicture = (event) => {
        if (!s.picture) return true;
        const at = s.picture.at;
        const [x, y] = onPage(event);
        return x >= at.x - eraserRadius && x <= at.x + at.width + eraserRadius && y >= at.y - eraserRadius && y <= at.y + at.height + eraserRadius;
    };
    const extend = (event) => {
        const points = s.current.points;
        const point = pointOf(event);
        const last = points[points.length - 1];
        // Movement under a pixel adds size to the record, not shape to the line.
        if (last && Math.hypot(point[0] - last[0], point[1] - last[1]) < 1) return;
        if (points.length >= s.maximumPoints) return;
        points.push(point);
    };

    // The distance from p to the segment a-b, and between the segments a-b and c-d.
    const toSegment = (p, a, b) => {
        const dx = b[0] - a[0];
        const dy = b[1] - a[1];
        const length = dx * dx + dy * dy;
        const t = length ? Math.max(0, Math.min(1, ((p[0] - a[0]) * dx + (p[1] - a[1]) * dy) / length)) : 0;
        return Math.hypot(p[0] - a[0] - t * dx, p[1] - a[1] - t * dy);
    };
    const side = (a, b, c) => Math.sign((b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]));
    const segments = (a, b, c, d) => {
        if (side(a, b, c) * side(a, b, d) < 0 && side(c, d, a) * side(c, d, b) < 0) return 0;
        return Math.min(toSegment(a, c, d), toSegment(b, c, d), toSegment(c, a, b), toSegment(d, a, b));
    };
    const near = (stroke, from, to) => {
        const reach = eraserRadius + width() / 2;
        const points = stroke.points;
        if (points.length === 1) return segments(points[0], points[0], from, to) <= reach;
        for (let index = 1; index < points.length; ++index) {
            if (segments(points[index - 1], points[index], from, to) <= reach) return true;
        }
        return false;
    };
    const eraseAlong = (event) => {
        const to = onPage(event);
        const from = s.eraserAt || to;
        s.eraserAt = to;
        const kept = s.strokes.filter((stroke) => !near(stroke, from, to));
        if (kept.length !== s.strokes.length) {
            s.strokes = kept;
            render();
        }
    };

    // --- The pointer ---------------------------------------------------------------------------
    const down = (event) => {
        if (event.button !== 0 || s.pointer !== null) return;
        event.preventDefault();
        event.stopPropagation();
        if (!onPicture(event)) return;
        if (s.pen.eraser) {
            s.pointer = event.pointerId;
            s.beforeErasing = s.strokes.slice();
            s.eraserAt = null;
            eraseAlong(event);
        } else {
            if (s.strokes.length >= s.maximumStrokes) {
                s.full = true;
                changedNow();
                return;
            }
            s.pointer = event.pointerId;
            s.current = {points: [], colour: s.pen.colour, shown: s.pen.shown};
            extend(event);
            s.currentPath = newPath(s.current);
            s.svg.appendChild(s.currentPath);
        }
        try {
            s.host.setPointerCapture(event.pointerId);
        } catch (e) {
            // A pointer the page no longer has: the press still draws a dot.
        }
    };
    const move = (event) => {
        if (event.pointerId !== s.pointer) return;
        event.preventDefault();
        event.stopPropagation();
        const all = typeof event.getCoalescedEvents === 'function' ? event.getCoalescedEvents() : [];
        for (const one of all.length ? all : [event]) {
            if (s.pen.eraser) eraseAlong(one);
            else if (s.current) extend(one);
        }
        if (s.current && s.currentPath) s.currentPath.setAttribute('d', pathOf(s.current.points));
    };
    const up = (event) => {
        if (event.pointerId !== s.pointer) return;
        event.preventDefault();
        event.stopPropagation();
        s.pointer = null;
        if (s.pen.eraser || !s.current) {
            // One Undo puts back what one drag removed.
            if (s.beforeErasing && s.beforeErasing.length !== s.strokes.length) {
                s.history.push(s.beforeErasing);
                changedNow();
            }
            s.beforeErasing = null;
            s.eraserAt = null;
            return;
        }
        const stroke = s.current;
        s.current = null;
        if (event.type === 'pointercancel' || !stroke.points.length) {
            render();
            return;
        }
        s.history.push(s.strokes.slice());
        s.strokes.push(stroke);
        s.full = false;
        render();
        changedNow();
        measureSoon();
    };
    const swallow = (event) => {
        if (!s.host) return;
        event.preventDefault();
        event.stopPropagation();
    };
    const key = (event) => {
        if (event.key === 'Escape' && s.host && !event.metaKey && !event.ctrlKey && !event.altKey && !event.shiftKey) {
            event.preventDefault();
            event.stopPropagation();
            api.stop();
            s.dropped = true;
            return;
        }
        const undoKey = (event.metaKey || event.ctrlKey) && !event.altKey && !event.shiftKey && (event.key === 'z' || event.key === 'Z');
        if (!undoKey || !s.host) return;
        event.preventDefault();
        event.stopPropagation();
        api.undo();
    };
    const cursor = () => {
        if (!s.pen.eraser) return 'crosshair';
        const ring = "<svg xmlns='http://www.w3.org/2000/svg' width='22' height='22'><circle cx='11' cy='11' r='8' fill='none' stroke='white' stroke-width='3'/>"
            + "<circle cx='11' cy='11' r='8' fill='none' stroke='black' stroke-width='1.2'/></svg>";
        return 'url("data:image/svg+xml;utf8,' + encodeURIComponent(ring) + '") 11 11, crosshair';
    };

    const api = {
        start(args) {
            api.stop();
            s.dropped = false;
            const host = doc.createElement('thoughts-drawing');
            important(host, {
                position: 'absolute', left: '0px', top: '0px', width: '0px', height: '0px', margin: '0px', padding: '0px', border: '0px',
                display: 'block', 'z-index': '2147483647', 'pointer-events': 'auto', background: 'transparent', opacity: '1',
                visibility: 'visible', transform: 'none', 'touch-action': 'none', 'user-select': 'none', '-webkit-user-select': 'none',
                overflow: 'visible', 'box-sizing': 'content-box',
            });
            const root = host.attachShadow({mode: 'closed'});
            const svg = doc.createElementNS(svgNS, 'svg');
            svg.style.setProperty('position', 'absolute');
            svg.style.setProperty('left', '0px');
            svg.style.setProperty('top', '0px');
            svg.style.setProperty('overflow', 'visible');
            svg.style.setProperty('pointer-events', 'none');
            s.host = host;
            s.svg = svg;
            s.maximumStrokes = Number(args.maximumStrokes) > 0 ? Number(args.maximumStrokes) : 200;
            s.maximumPoints = Number(args.maximumPoints) > 0 ? Number(args.maximumPoints) : 5000;
            const picture = args.picture;
            const pixels = picture && Array.isArray(picture.pixels) ? picture.pixels.map(Number) : [0, 0];
            if (picture && picture.png && pixels[0] > 0 && pixels[1] > 0) {
                // A picture of the page, drawn on instead of the page where it lies.
                const ratio = window.devicePixelRatio || 1;
                const place = Array.isArray(picture.place) && picture.place.length === 4 ? picture.place.map(Number)
                    : [window.scrollX, window.scrollY, pixels[0] / ratio, pixels[1] / ratio];
                const canvas = doc.createElement('canvas');
                canvas.style.setProperty('position', 'absolute');
                canvas.style.setProperty('width', place[2] + 'px');
                canvas.style.setProperty('height', place[3] + 'px');
                canvas.style.setProperty('box-shadow', '0 0 0 1px rgba(0, 0, 0, 0.35), 0 2px 12px rgba(0, 0, 0, 0.25)');
                canvas.style.setProperty('pointer-events', 'none');
                canvas.style.setProperty('background', 'white');
                s.picture = {canvas, at: {x: place[0], y: place[1], width: place[2], height: place[3]}};
                root.appendChild(canvas);
                // Its bytes, never an address: the page's rules for images do not apply.
                const bytes = Uint8Array.from(atob(picture.png), (c) => c.charCodeAt(0));
                createImageBitmap(new Blob([bytes], {type: 'image/png'})).then((bitmap) => {
                    if (!s.picture || s.picture.canvas !== canvas) return;
                    canvas.width = bitmap.width;
                    canvas.height = bitmap.height;
                    canvas.getContext('2d').drawImage(bitmap, 0, 0);
                }, () => {});
            } else {
                s.picture = null;
            }
            const at = s.picture ? s.picture.at : null;
            s.strokes = (args.strokes || []).map((stroke) => ({
                points: (stroke.points || []).map((point) => at ? [round(at.x + Number(point[0]) * at.width), round(at.y + Number(point[1]) * at.height)]
                                                                : [round(Number(point[0])), round(Number(point[1]))]),
                colour: stroke.colour || '',
                shown: stroke.shown || '',
            }));
            s.initial = JSON.stringify(plain(s.strokes));
            s.history = [];
            s.full = false;
            s.revision = 1;
            s.changed = false;
            s.changedAt = 1;
            s.pointer = null;
            s.current = null;
            api.pen(args.pen || {});
            root.appendChild(svg);
            doc.documentElement.appendChild(host);
            listen(host, 'pointerdown', down, true);
            listen(host, 'pointermove', move, true);
            listen(host, 'pointerup', up, true);
            listen(host, 'pointercancel', up, true);
            for (const type of ['click', 'dblclick', 'auxclick', 'mousedown', 'mouseup', 'contextmenu', 'dragstart', 'selectstart']) listen(host, type, swallow, true);
            listen(window, 'keydown', key, true);
            listen(window, 'resize', measureSoon, false);
            if (typeof ResizeObserver === 'function') {
                s.observer = new ResizeObserver(measureSoon);
                s.observer.observe(doc.documentElement);
                if (doc.body) s.observer.observe(doc.body);
            }
            // Content that grows without changing the size of the body (a page that loads more).
            s.timer = setInterval(measure, 1500);
            measure();
            render();
            if (Array.isArray(args.scrollTo)) window.scrollTo({left: Number(args.scrollTo[0]) || 0, top: Number(args.scrollTo[1]) || 0, behavior: 'instant'});
            return {page: s.page, view: api.view()};
        },
        pen(args) {
            s.pen = {colour: args.colour || '', shown: args.shown || s.pen.shown || '#1565c0', eraser: !!args.eraser};
            if (s.host) important(s.host, {cursor: cursor()});
            return {};
        },
        view() {
            const root = doc.documentElement;
            return [round(window.scrollX), round(window.scrollY), root.clientWidth, root.clientHeight];
        },
        state() {
            if (s.changedAt !== s.revision) {
                s.changed = JSON.stringify(plain(s.strokes)) !== s.initial;
                s.changedAt = s.revision;
            }
            return {revision: s.revision, count: s.strokes.length, undo: s.history.length > 0, changed: s.changed, full: s.full};
        },
        undo() {
            if (!s.history.length || s.pointer !== null) return api.state();
            s.strokes = s.history.pop();
            s.full = false;
            render();
            changedNow();
            return api.state();
        },
        clear() {
            if (!s.strokes.length) return api.state();
            s.history.push(s.strokes);
            s.strokes = [];
            s.full = false;
            render();
            changedNow();
            return api.state();
        },
        strokes() {
            measure();
            const answer = {strokes: plain(s.strokes), page: s.page, view: api.view(), ratio: window.devicePixelRatio || 1};
            if (s.picture) answer.picture = [s.picture.at.x, s.picture.at.y, s.picture.at.width, s.picture.at.height];
            return answer;
        },
        hide(args) {
            if (s.host) important(s.host, {visibility: args.hidden ? 'hidden' : 'visible'});
            return {};
        },
        stop() {
            for (const remove of s.listeners.splice(0)) remove();
            if (s.observer) s.observer.disconnect();
            s.observer = null;
            if (s.timer) clearInterval(s.timer);
            s.timer = 0;
            if (s.frame) cancelAnimationFrame(s.frame);
            s.frame = 0;
            if (s.host) s.host.remove();
            s.host = null;
            s.svg = null;
            s.picture = null;
            s.current = null;
            s.pointer = null;
            return {};
        },
        active() {
            return !!s.host && s.host.isConnected;
        },
        dropped() {
            return s.dropped;
        },
    };
    return api;
};

const drawing = globalThis[KEY] || (globalThis[KEY] = make());
const name = String(request.name || '');
if (name === 'state' && !drawing.active() && drawing.dropped()) return JSON.stringify({ok: true, dropped: true, count: 0});
if (name !== 'start' && name !== 'stop' && !drawing.active()) return JSON.stringify({ok: false, error: 'no drawing in this page'});
if (!['start', 'pen', 'state', 'undo', 'clear', 'strokes', 'hide', 'stop'].includes(name)) return JSON.stringify({ok: false, error: 'unknown call ' + name});
try {
    return JSON.stringify(Object.assign({ok: true}, drawing[name](request.args || {})));
} catch (error) {
    return JSON.stringify({ok: false, error: String(error && error.message ? error.message : error)});
}
