#!/usr/bin/env node
/*
  Check the runtime's host policies that protect the page, not the module.

  Usage: tests/web/test_host_policy.mjs [build-dir]

  Everything here is JavaScript behaviour of web/sdlop.mjs, so it runs under
  node without a wasm module or a browser - the host object is built directly:

    1. sdlop_host_eval() is a test hook, not an API: it must refuse to run
       anything unless the host was loaded with { allowEval: true };
    2. SDL_OpenURL() must only open http(s) URLs - a page that embeds a module
       it does not trust must not be talked into javascript: or data: URLs
       (which run in the same origin);
    3. the motion-permission state machine (iOS 13+) must not cache a request
       that was made outside a user gesture: the first answer is "prompt", and
       a later call from a gesture has to reach the platform again and succeed.
       "denied" is final and is not asked twice. The retry is automatic: an app
       that opened its sensors in SDL_AppInit gets one on the first deliberate
       pointer/touch press without doing anything - not on a keystroke or a
       press aimed at a text field, and not at all with
       loadSDLop({ autoMotionPermission: false }).

  The runtime is loaded from the build directory, where webgl_glue.mjs has been
  generated (the source tree has no copy).

  Exit code: 0 when every check passes.
*/

import { fileURLToPath } from "node:url";
import { dirname, resolve } from "node:path";

const here = dirname(fileURLToPath(import.meta.url));

let failures = 0;

function check(ok, what, ...detail) {
    if (ok) {
        console.log("ok   " + what);
    } else {
        failures++;
        console.log("FAIL " + what + (detail.length ? ": " + detail.join(" ") : ""));
    }
}

/* A page with no DeviceMotionEvent at all (node) is the "no permission gate on
 * this platform" case that the modules built by the test runners do not cover. */
function makeWindow({ motion = null } = {}) {
    const opened = [];
    const listeners = new Map();
    const win = {
        opened,
        DeviceMotionEvent: motion ? class DeviceMotionEvent {} : undefined,
        open(url, target, features) {
            opened.push({ url, target, features });
            return { opener: null };
        },
        addEventListener(name, fn) {
            listeners.set(name, fn);
        },
        removeEventListener(name) {
            listeners.delete(name);
        },
        listeners,
    };
    if (motion) {
        win.DeviceMotionEvent.requestPermission = motion;
    }
    return win;
}

/* A promise that never settles would end the process with code 0 and no
 * verdict at all - a green test that checked nothing. Fail loudly instead. */
const watchdog = setTimeout(() => {
    console.error("test_host_policy: FAIL (timed out: a promise never settled)");
    process.exit(1);
}, 20000);

async function main() {
    const buildDir = resolve(process.argv[2] || process.cwd());
    const runtimePath = resolve(buildDir, "web/sdlop.mjs");
    let runtime;
    try {
        runtime = await import(runtimePath);
    } catch (error) {
        console.error(`cannot load ${runtimePath}: ${error.message}`);
        return 2;
    }

    globalThis.location = { href: "https://example.com/app/index.html" };

    /* ---------- 1. sdlop_host_eval is opt-in ---------- */
    {
        const win = makeWindow();
        globalThis.window = win;
        const guarded = new runtime.SDLopHost({});
        globalThis.__sdlopPolicyCanary = false;
        guarded.evaluate("globalThis.__sdlopPolicyCanary = true");
        check(globalThis.__sdlopPolicyCanary === false,
              "evaluate() does nothing without allowEval");
        check(guarded.log.some((line) => line.includes("allowEval")),
              "and says why", JSON.stringify(guarded.log));
        check(typeof guarded.options.allowEval === "undefined",
              "the default is 'off', not 'undefined means on'");

        const allowed = new runtime.SDLopHost({ allowEval: true });
        allowed.evaluate("globalThis.__sdlopPolicyCanary = true");
        check(globalThis.__sdlopPolicyCanary === true,
              "evaluate() runs the script with allowEval");
        delete globalThis.__sdlopPolicyCanary;
    }

    /* ---------- 2. SDL_OpenURL only opens http(s) ---------- */
    {
        const win = makeWindow();
        globalThis.window = win;
        const host = new runtime.SDLopHost({});

        check(host.openURL("javascript:alert(1)") === false,
              "javascript: URLs are refused");
        check(host.openURL("data:text/html,<script>alert(1)</script>") === false,
              "data: URLs are refused");
        check(host.openURL("file:///etc/passwd") === false,
              "file: URLs are refused");
        check(host.openURL("http://[not a host") === false,
              "a string that cannot be parsed as a URL is refused");
        check(win.opened.length === 0,
              "none of the refused URLs reached window.open()", JSON.stringify(win.opened));

        check(host.openURL("https://example.com/game") === true,
              "https: opens");
        check(host.openURL("http://example.com/plain") === true,
              "http: opens");
        check(win.opened.length === 2 && win.opened[0].url === "https://example.com/game",
              "with the URL as given", JSON.stringify(win.opened));
        check(win.opened.every((o) => o.features === "noopener" && o.target === "_blank"),
              "in a new tab, without an opener", JSON.stringify(win.opened));

        /* the C side must be able to fail too: SDL_OpenURL() reports the refusal */
        host.memory = { string: () => "javascript:alert(1)" };
        const imports = host.makeHostModule();
        check(imports.sdlop_host_open_url(0) === 0,
              "the import returns 0 for a refused URL");
        host.memory = { string: () => "https://example.com/via-import" };
        check(imports.sdlop_host_open_url(0) === 1,
              "and 1 for a URL it opened");
    }

    /* ---------- 3. motion permission: a refused request is not a verdict ---------- */
    {
        /* iOS-like: the platform rejects unless it is inside a user gesture */
        const page = { gesture: false, asks: 0, verdict: "granted" };
        const win = makeWindow({
            motion: () => {
                page.asks++;
                if (!page.gesture) {
                    return Promise.reject(new Error("requires a user gesture"));
                }
                return Promise.resolve(page.verdict);
            },
        });
        globalThis.window = win;
        const host = new runtime.SDLopHost({});

        /* a watch during startup, i.e. the case the sensor backend hits */
        host.sensorWatch(1, true);
        await new Promise((r) => setTimeout(r, 0));

        const first = await host.requestMotionPermission();
        check(first === "prompt",
              "a request made without a gesture answers 'prompt', not the error text", first);
        check(host.motionPermissionError !== null,
              "the reason is kept separately", String(host.motionPermissionError));
        check(host.sensorWatches.has(1),
              "the watch stays registered, so a later grant still delivers");

        page.gesture = true;
        const second = await host.requestMotionPermission();
        check(second === "granted",
              "the same call after a user gesture reaches the platform again and succeeds", second);
        check(page.asks >= 2,
              "which means it really asked twice", String(page.asks));
        check(host.motionPermissionState === "granted",
              "and the granted state is remembered");

        const asksWhenGranted = page.asks;
        const third = await host.requestMotionPermission();
        check(third === "granted" && page.asks === asksWhenGranted,
              "a granted permission is not asked again", String(page.asks));

        /* denied is final */
        const deniedPage = { asks: 0 };
        const deniedWin = makeWindow({
            motion: () => {
                deniedPage.asks++;
                return Promise.resolve("denied");
            },
        });
        globalThis.window = deniedWin;
        const deniedHost = new runtime.SDLopHost({});
        check((await deniedHost.requestMotionPermission()) === "denied",
              "a denied platform answers 'denied'");
        check((await deniedHost.requestMotionPermission()) === "denied" && deniedPage.asks === 1,
              "and is not asked a second time", String(deniedPage.asks));

        /* a browser with no permission gate answers at once */
        globalThis.window = makeWindow();
        const plainHost = new runtime.SDLopHost({});
        check((await plainHost.requestMotionPermission()) === "granted",
              "a browser without requestPermission() needs no permission");

        /* ---------- 3b. the retry is automatic: the app does not have to know ---------- */
        /* An app opens its sensors in SDL_AppInit, where there is never a
         * gesture, and iOS then refuses for good unless somebody asks again from
         * inside a handler. The runtime arms that second ask itself. */
        const autoPage = { gesture: false, asks: 0 };
        const autoWin = makeWindow({
            motion: () => {
                autoPage.asks++;
                return autoPage.gesture
                    ? Promise.resolve("granted")
                    : Promise.reject(new Error("requires a user gesture"));
            },
        });
        globalThis.window = autoWin;
        const autoHost = new runtime.SDLopHost({});
        autoHost.sensorWatch(1, true);
        await new Promise((r) => setTimeout(r, 0));
        check(autoHost.motionPermissionState === "prompt",
              "a startup request lands outside a gesture and stays undecided",
              String(autoHost.motionPermissionState));
        check(typeof autoWin.listeners.get("pointerdown") === "function",
              "the runtime arms a retry on the next gesture by itself");
        const asksBeforeGesture = autoPage.asks;
        autoPage.gesture = true;
        const tap = autoWin.listeners.get("pointerdown");
        if (typeof tap === "function") {
            tap(); /* the user taps the page */
        }
        await new Promise((r) => setTimeout(r, 0));
        check(autoHost.motionPermissionState === "granted",
              "the first gesture asks from inside the handler and is granted",
              String(autoHost.motionPermissionState));
        check(autoPage.asks > asksBeforeGesture,
              "which means the platform was really asked again", String(autoPage.asks));
        check(!autoWin.listeners.has("pointerdown") && !autoWin.listeners.has("keydown"),
              "and the retry listeners are gone once the answer is in");
        check(typeof autoWin.listeners.get("devicemotion") === "function",
              "the devicemotion listener that was opened at startup is still there");

        /* nothing is left armed when the last watch closes */
        const idlePage = { gesture: false, asks: 0 };
        const idleWin = makeWindow({
            motion: () => {
                idlePage.asks++;
                return Promise.reject(new Error("requires a user gesture"));
            },
        });
        globalThis.window = idleWin;
        const idleHost = new runtime.SDLopHost({});
        idleHost.sensorWatch(1, true);
        await new Promise((r) => setTimeout(r, 0));
        check(typeof idleWin.listeners.get("pointerdown") === "function",
              "an undecided permission is armed while a sensor is open");
        idleHost.sensorWatch(1, false);
        check(!idleWin.listeners.has("pointerdown") && !idleWin.listeners.has("devicemotion"),
              "closing the last sensor leaves no gesture or devicemotion listener behind");
    }

    /* ---------- 3c. which gestures count, and who may turn the retry off ---------- */
    {
        /* Typing is not a request for motion data: no key listener at all, and a
         * press on a text-entry control does not consume the retry either - the
         * iOS prompt appearing over somebody's form field is the surprise that
         * gets a page blocked. */
        const page = { gesture: false, asks: 0 };
        const win = makeWindow({
            motion: () => {
                page.asks++;
                return page.gesture ? Promise.resolve("granted")
                                    : Promise.reject(new Error("requires a user gesture"));
            },
        });
        globalThis.window = win;
        const host = new runtime.SDLopHost({});
        host.sensorWatch(1, true);
        await new Promise((r) => setTimeout(r, 0));
        check(!win.listeners.has("keydown"),
              "typing is not listened for, so a keystroke cannot raise the motion prompt");
        check(typeof win.listeners.get("pointerdown") === "function",
              "pointer and touch presses still are");

        /* a tap in a form field: a gesture by the spec, not a request for tilt */
        page.gesture = true;
        const input = { nodeType: 1, tagName: "INPUT", parentNode: null };
        win.listeners.get("pointerdown")({ target: input });
        await new Promise((r) => setTimeout(r, 0));
        check(page.asks === 1 && host.motionPermissionState === "prompt",
              "a press inside a text input does not ask (or consume the retry)",
              `${page.asks} asks, state ${host.motionPermissionState}`);
        check(typeof win.listeners.get("pointerdown") === "function",
              "which leaves the retry armed for a deliberate press");
        const text = { nodeType: 3, parentNode: { nodeType: 1, tagName: "DIV", isContentEditable: true, parentNode: null } };
        win.listeners.get("pointerdown")({ target: text });
        await new Promise((r) => setTimeout(r, 0));
        check(page.asks === 1, "neither does a press inside a contenteditable", String(page.asks));

        /* the page's own canvas: a deliberate press */
        win.listeners.get("pointerdown")({ target: { nodeType: 1, tagName: "CANVAS", parentNode: null } });
        await new Promise((r) => setTimeout(r, 0));
        check(host.motionPermissionState === "granted",
              "a press on the canvas is deliberate and grants", String(host.motionPermissionState));

        /* an app that wants to drive the prompt itself can turn the retry off */
        const offPage = { asks: 0 };
        const offWin = makeWindow({
            motion: () => {
                offPage.asks++;
                return Promise.reject(new Error("requires a user gesture"));
            },
        });
        globalThis.window = offWin;
        const offHost = new runtime.SDLopHost({ autoMotionPermission: false });
        offHost.sensorWatch(1, true);
        await new Promise((r) => setTimeout(r, 0));
        check(!offWin.listeners.has("pointerdown") && !offWin.listeners.has("touchend"),
              "autoMotionPermission: false installs no gesture listeners at all");
        check(offPage.asks === 1,
              "the runtime still asks once when the watch starts", String(offPage.asks));
        check((await offHost.requestMotionPermission()) === "prompt",
              "and an explicit call from the app is still how it asks again");

        /* one tap, one request: the retry's ask is in flight when the app's own
         * button handler asks too, and the app must not add a second request */
        const dupePage = { asks: 0, resolvers: [], grant: false };
        const dupeWin = makeWindow({
            motion: () => {
                dupePage.asks++;
                if (!dupePage.grant) {
                    return Promise.reject(new Error("requires a user gesture"));
                }
                return new Promise((resolve) => dupePage.resolvers.push(resolve));
            },
        });
        globalThis.window = dupeWin;
        const dupeHost = new runtime.SDLopHost({});
        dupeHost.sensorWatch(1, true);
        await new Promise((r) => setTimeout(r, 0));
        dupePage.grant = true;
        dupeWin.listeners.get("pointerdown")({ target: { nodeType: 1, tagName: "CANVAS" } });
        const asksAfterTap = dupePage.asks;
        const appCall = dupeHost.requestMotionPermission(); /* the app's click handler */
        check(dupePage.asks === asksAfterTap,
              "the app's own call during the same tap joins the request in flight",
              `${dupePage.asks} asks (tap made ${asksAfterTap})`);
        await new Promise((r) => setTimeout(r, 0)); /* let the tap's request reach the stub */
        check(dupePage.resolvers.length === 1,
              "the tap's one request did reach the platform", String(dupePage.resolvers.length));
        for (const resolve of dupePage.resolvers) {
            resolve("granted");
        }
        const appAnswer = await appCall;
        check(appAnswer === "granted" && (await dupeHost.requestMotionPermission()) === "granted",
              "and both callers see the granted answer", String(appAnswer));
    }

    clearTimeout(watchdog);
    console.log(failures === 0 ? "test_host_policy: PASS" : `test_host_policy: FAIL (${failures} checks)`);
    return failures === 0 ? 0 : 1;
}

main().then((code) => {
    process.exitCode = code;
}).catch((error) => {
    console.error(error);
    process.exitCode = 2;
});
