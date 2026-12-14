// SPDX-License-Identifier: GPL-2.0-or-later
// Shift taps an HTML page hears (part/shifttap.h): Shift pressed and let go on its own within 800 ms,
// with no other key, click or wheel turn meanwhile, and not in a text field of the page. Keys the page
// has never reach Thoughts, so the page counts its taps and Thoughts asks for them: one tap starts
// drawing as the pencil does, the next saves the drawing (Part::shiftTapped). Thoughts Web has the same
// rule (thoughts-server web/js/shift-tap.js).
//
// The body of a function Thoughts runs in the page as draw.js (in a live page's isolated script world,
// in an embedded page next to the viewer), often while the page is shown. The first run in a document
// starts listening. Each run answers {"ok": true, "taps": n}: the taps since the run before, of the
// last 1.5 seconds (older ones were heard while nobody asked, and are no longer meant).
const KEY = '__thoughtsShiftTaps';
const TAP_MS = 800;
const FRESH_MS = 1500;
let taps = globalThis[KEY];
if (!taps) {
    taps = globalThis[KEY] = {heard: [], downAt: 0, buttons: 0};
    const editable = (element) => !!element && element.nodeType === 1 && (element.isContentEditable || !!element.closest('input, textarea, select'));
    const cancel = () => {
        taps.downAt = 0;
    };
    window.addEventListener('keydown', (event) => {
        if (!event.isTrusted) return;
        if (event.key !== 'Shift' || event.ctrlKey || event.altKey || event.metaKey) {
            cancel();
            return;
        }
        if (event.repeat) return;
        taps.downAt = taps.buttons || editable(document.activeElement) ? 0 : performance.now();
    }, true);
    window.addEventListener('keyup', (event) => {
        if (!event.isTrusted || event.key !== 'Shift' || !taps.downAt) return;
        const now = performance.now();
        const quick = now - taps.downAt <= TAP_MS;
        taps.downAt = 0;
        if (quick) taps.heard.push(now);
    }, true);
    // A button held (a stroke, a selection under way) or pressed meanwhile: Shift is the click's.
    window.addEventListener('pointerdown', (event) => {
        taps.buttons = event.buttons;
        cancel();
    }, true);
    for (const type of ['pointerup', 'pointercancel']) window.addEventListener(type, (event) => {
        taps.buttons = type === 'pointerup' ? event.buttons : 0;
    }, true);
    window.addEventListener('wheel', cancel, {capture: true, passive: true});
    window.addEventListener('blur', () => {
        cancel();
        taps.buttons = 0;
    }, false);
}
const now = performance.now();
const count = taps.heard.filter((at) => now - at <= FRESH_MS).length;
taps.heard = [];
return JSON.stringify({ok: true, taps: count});
