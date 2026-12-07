#!/usr/bin/env node
/*
 * Unit test for the visible-pixel check in run_browser_test.mjs.
 *
 * The check exists because "ready == 1 && frames > 0" cannot tell a rendered
 * frame from an empty one. That means the check itself has to be tested: it
 * must accept the picture examples/webgpu_triangle.c really draws, and it must
 * reject a blank canvas, the page background, and a half-drawn frame.
 *
 * The C source is parsed for its two colours rather than hard-coding them a
 * second time, so a change to the example shows up here as a failure instead
 * of a silently stale expectation.
 */
import { readFile } from "node:fs/promises";
import { resolve, dirname } from "node:path";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const repo = resolve(here, "..", "..");

/* --- the tolerance rule, exactly as run_browser_test.mjs applies it --- */
const NEAR = (got, want, tol = 3) =>
    Array.isArray(got) && got.length >= 3 &&
    Math.abs(got[0] - want[0]) <= tol &&
    Math.abs(got[1] - want[1]) <= tol &&
    Math.abs(got[2] - want[2]) <= tol;

const f32To8 = (v) => Math.round(Math.min(Math.max(v, 0), 1) * 255);

/* --- read the example's colours out of the C source --- */
const src = await readFile(resolve(repo, "examples/webgpu_triangle.c"), "utf8");

const clearMatch = src.match(/clearValue\s*=\s*\(WGPUColor\)\s*\{\s*([-\d.]+)\s*,\s*([-\d.]+)\s*,\s*([-\d.]+)/);
const fragMatch = src.match(/fs_main\(\)[^{]*\{\s*return\s+vec4f\(\s*([-\d.]+)\s*,\s*([-\d.]+)\s*,\s*([-\d.]+)/);

if (!clearMatch || !fragMatch) {
    console.error("FAIL could not find the clear colour and fragment colour in examples/webgpu_triangle.c");
    console.error("     (the pixel check in run_browser_test.mjs hard-codes the same two colours)");
    process.exit(1);
}

const CLEAR = [+clearMatch[1], +clearMatch[2], +clearMatch[3]].map(f32To8);
const TRIANGLE = [+fragMatch[1], +fragMatch[2], +fragMatch[3]].map(f32To8);

console.log(`example clear colour    : ${CLEAR}  (${clearMatch[1]}, ${clearMatch[2]}, ${clearMatch[3]})`);
console.log(`example triangle colour : ${TRIANGLE}  (${fragMatch[1]}, ${fragMatch[2]}, ${fragMatch[3]})`);

/* --- the expectation run_browser_test.mjs hard-codes --- */
const EXPECTED_CLEAR = [6, 9, 20];
const EXPECTED_TRIANGLE = [31, 184, 240];

const problems = [];
if (CLEAR.join() !== EXPECTED_CLEAR.join()) {
    problems.push(`clear colour drifted to ${CLEAR} but run_browser_test.mjs expects ${EXPECTED_CLEAR}`);
}
if (TRIANGLE.join() !== EXPECTED_TRIANGLE.join()) {
    problems.push(`triangle colour drifted to ${TRIANGLE} but run_browser_test.mjs expects ${EXPECTED_TRIANGLE}`);
}

/* --- the check must accept a real frame, with alpha included --- */
const cases = [
    ["a real frame (centre on the triangle, corner on the clear)", true,
        [[31, 184, 240, 255], [6, 9, 20, 255]]],
    ["one 8-bit step off (rounding)", true,
        [[32, 185, 239, 255], [7, 8, 21, 255]]],
    ["a blank canvas (never rendered into)", false,
        [[0, 0, 0, 0], [0, 0, 0, 0]]],
    ["the page background leaking through", false,
        [[16, 16, 20, 255], [16, 16, 20, 255]]],
    ["clear only - the draw never happened", false,
        [[6, 9, 20, 255], [6, 9, 20, 255]]],
    ["triangle only - the clear never happened", false,
        [[31, 184, 240, 255], [31, 184, 240, 255]]],
    ["nothing sampled at all", false,
        [null, null]],
];

let failures = 0;
for (const [name, shouldPass, [centre, corner]] of cases) {
    const actual = (() => {
        if (!centre || !corner) {
            return false; /* what the runner does when the probe produced no result */
        }
        return NEAR(centre, [31, 184, 240]) && NEAR(corner, [6, 9, 20]);
    })();
    const ok = actual === shouldPass;
    if (!ok) failures++;
    console.log(`${ok ? "PASS" : "FAIL"} ${name} -> ${actual ? "render" : "no render"} (expected ${shouldPass ? "render" : "no render"})`);
}

for (const problem of problems) {
    failures++;
    console.log(`FAIL ${problem}`);
}

if (failures > 0) {
    console.error(`FAIL ${failures} problem(s)`);
    process.exit(1);
}
console.log("PASS the visible-pixel check accepts a real frame and rejects every empty one");
