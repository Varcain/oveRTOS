/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import vm from "node:vm";

const BOARD_JS = new URL("../../sim/dashboard/board.js", import.meta.url);
const noop = () => {};

function makeEl(tag, id = "") {
    const classes = new Set();
    const el = {
        tagName: tag.toUpperCase(), id, className: "", textContent: "",
        style: { setProperty: noop }, dataset: {}, children: [], rows: [], options: [],
        hidden: false, disabled: false, offsetWidth: 0, offsetHeight: 0,
        clientWidth: 0, clientHeight: 0, scrollWidth: 0,
        classList: {
            add: (...c) => c.forEach((x) => classes.add(x)),
            remove: (...c) => c.forEach((x) => classes.delete(x)),
            toggle: (c, f) => (f === undefined ? (classes.has(c) ? classes.delete(c) : classes.add(c)) : f ? classes.add(c) : classes.delete(c)),
            contains: (c) => classes.has(c),
        },
        appendChild(child) {
            if (child.parentElement) child.remove();
            child.parentElement = el;
            el.children.push(child);
            return child;
        },
        remove() {
            if (!el.parentElement) return;
            const i = el.parentElement.children.indexOf(el);
            if (i >= 0) el.parentElement.children.splice(i, 1);
            el.parentElement = null;
        },
        querySelector: () => null,
        querySelectorAll: () => [],
        addEventListener: noop,
        getBoundingClientRect: () => ({ width: el.offsetWidth, height: el.offsetHeight, left: 0, top: 0 }),
    };
    return el;
}

/* Boot board.js against a minimal DOM modeling the stage, PCB, LCD and
 * parts row with fractional sizes and classic scrollbars. */
async function bootBoard({ stageW, stageH, rowNat = 855, chromeFrac = 0.3 }) {
    const ids = new Map();
    const byId = (id) => {
        if (!ids.has(id)) ids.set(id, makeEl("div", id));
        return ids.get(id);
    };
    const stage = byId("bv-stage");
    const pcb = byId("pcb");
    const cv = byId("display-canvas");
    const mcuLive = byId("bv-mcu-live"); mcuLive.textContent = "CPU --";
    const ramLive = byId("bv-ram-live"); ramLive.textContent = "heap --";
    byId("bv-ram-fill");
    const pad = 16, bezelX = 20;

    let glass, row, bezel;
    let hasV = false, hasH = false;
    let layoutCalls = 0;
    const roObs = [];
    const rafQueue = [];

    pcb.appendChild = (child) => {
        child.parentElement = pcb;
        pcb.children.push(child);
        if (child.className === "pcb-lcd") {
            bezel = child.children[0];
            glass = bezel.children[0];
        } else if (child.className === "pcb-row") {
            row = child;
            Object.defineProperty(row, "scrollWidth", { get: () => (layoutCalls++, rowNat) });
        }
        return child;
    };
    pcb.querySelector = (sel) => (sel === ".lcd-glass" ? glass : sel === ".pcb-row" ? row : null);

    const glassH = () => parseFloat(cv.style.height) || 272;
    const glassW = () => parseFloat(cv.style.width) || 480;
    const pcbHReal = () => {
        const z = Number(row.style.zoom) || 1;
        const rows = row.style.maxWidth === "none" ? 1 : 2;
        return 58 + 20 + glassH() + 18 + (18 + rows * 100) * z + chromeFrac;
    };

    const origAppend = pcb.appendChild;
    pcb.appendChild = (child) => {
        origAppend(child);
        if (glass) {
            glass.getBoundingClientRect = () => ({ width: glassW(), height: glassH() });
            Object.defineProperty(glass, "offsetWidth", { get: () => Math.round(glassW()) });
            Object.defineProperty(glass, "offsetHeight", { get: () => Math.round(glassH()) });
            bezel.getBoundingClientRect = () => ({ width: glassW() + bezelX, height: glassH() + bezelX });
            Object.defineProperty(bezel, "offsetWidth", { get: () => Math.round(glassW() + bezelX) });
        }
        return child;
    };

    pcb.getBoundingClientRect = () => ({ width: parseFloat(pcb.style.width) || 0, height: pcbHReal() });
    Object.defineProperty(pcb, "offsetHeight", { get: () => Math.round(pcbHReal()) });
    stage.getBoundingClientRect = () => ({ width: stageW, height: stageH });
    Object.defineProperty(stage, "clientWidth", { get: () => Math.round(stageW - (hasV ? 15 : 0)) });
    Object.defineProperty(stage, "clientHeight", { get: () => Math.round(stageH - (hasH ? 15 : 0)) });

    const panes = { a: makeEl("div"), b: makeEl("div") };
    for (const p of Object.values(panes)) {
        const tabs = makeEl("div"), body = makeEl("div");
        p.querySelector = (sel) => (sel === ".bv-tabs" ? tabs : sel === ".bv-pane-body" ? body : null);
    }

    const body = makeEl("body");
    const origBodyAppend = body.appendChild;
    body.appendChild = (s) => {
        origBodyAppend(s);
        if (s.onload) queueMicrotask(() => s.onload());
        return s;
    };

    const ctx = {
        window: null,
        document: {
            readyState: "complete",
            title: "",
            body,
            getElementById: byId,
            createElement: (tag) => makeEl(tag),
            querySelector: (sel) => {
                const m = /\.bv-pane\[data-pane="([ab])"\]/.exec(sel);
                return m ? panes[m[1]] : null;
            },
            querySelectorAll: () => [],
            addEventListener: noop,
        },
        innerWidth: 1280,
        addEventListener: noop,
        dispatchEvent: noop,
        localStorage: { getItem: () => null, setItem: noop },
        fetch: () => Promise.resolve({
            ok: true,
            json: () => Promise.resolve({
                board: { name: "qemu-mps2-an500", display: { width: 480, height: 272 } },
                features: { display: true },
            }),
        }),
        getComputedStyle: (el) => (el === stage
            ? { paddingLeft: pad + "px", paddingRight: pad + "px", paddingTop: pad + "px", paddingBottom: pad + "px",
                borderLeftWidth: "0px", borderRightWidth: "0px", borderTopWidth: "0px", borderBottomWidth: "0px" }
            : { paddingLeft: "26px", paddingRight: "26px", borderLeftWidth: "1px", borderRightWidth: "1px" }),
        ResizeObserver: class {
            constructor(cb) { this.cb = cb; }
            observe(target, opts) { roObs.push({ target, opts, cb: this.cb }); }
        },
        requestAnimationFrame: (fn) => { rafQueue.push(fn); return rafQueue.length; },
        setTimeout, clearTimeout,
        Event: class { constructor(type) { this.type = type; } },
        console,
    };
    ctx.window = ctx;
    vm.runInNewContext(fs.readFileSync(BOARD_JS, "utf8"), ctx, { filename: "board.js" });
    await new Promise((r) => setImmediate(r));
    while (rafQueue.length) rafQueue.shift()();

    return {
        ctx, pcb, cv, row, roObs, rafQueue,
        setScrollbars(v, h) { hasV = v; hasH = h; },
        layoutCalls: () => layoutCalls,
        flushRaf() { while (rafQueue.length) rafQueue.shift()(); },
        pcbSize: () => ({ w: parseFloat(pcb.style.width), h: pcbHReal() }),
        innerMax: () => ({ w: stageW - 2 * pad, h: stageH - 2 * pad }),
    };
}

test("board: stage ResizeObserver watches border-box, not scrollbar-sensitive content-box", async () => {
    const env = await bootBoard({ stageW: 716.8, stageH: 470 });
    assert.equal(env.roObs.length, 1);
    assert.equal(env.roObs[0].opts && env.roObs[0].opts.box, "border-box");
});

test("board: layout fits inside fractional stage and zoomed chrome without triggering scrollbars", async () => {
    const env = await bootBoard({ stageW: 716.8, stageH: 470, chromeFrac: 0.4 });
    const sizeNoSB = env.pcbSize();
    const max = env.innerMax();
    assert.ok(sizeNoSB.w <= max.w, `pcb width ${sizeNoSB.w} exceeds inner width ${max.w}`);
    assert.ok(sizeNoSB.h <= max.h, `pcb height ${sizeNoSB.h} exceeds inner height ${max.h}`);

    /* Transient scrollbars must not change the computed layout. */
    env.setScrollbars(true, true);
    env.ctx.oveLayoutHost.layoutDisplay(480, 272);
    assert.deepEqual(env.pcbSize(), sizeNoSB);
});

test("board: live heap label growth triggers one relayout and ignores equal/shorter ticks", async () => {
    const env = await bootBoard({ stageW: 716.8, stageH: 470 });
    const before = env.layoutCalls();

    /* First thread snapshot widens "heap --" -> "heap 121.6 KB / 256.0 KB". */
    env.ctx.oveLayoutHost.on("threads", {
        threads: [{ tid: 1, name: "IDLE", state: 1, cpu: 72.4 }],
        heap: { used: 124500, total: 262144, peak: 140000 },
    });
    env.flushRaf();
    assert.equal(env.layoutCalls(), before + 1);

    /* Subsequent equal or shorter updates must not schedule relayouts. */
    env.ctx.oveLayoutHost.on("threads", {
        threads: [{ tid: 1, name: "IDLE", state: 1, cpu: 8.5 }],
        heap: { used: 42000, total: 262144, peak: 140000 },
    });
    env.flushRaf();
    assert.equal(env.layoutCalls(), before + 1);
});
