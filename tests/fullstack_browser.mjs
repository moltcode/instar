import assert from "node:assert/strict";
import {spawn} from "node:child_process";
import {once} from "node:events";

const [binary, profile, base] = process.argv.slice(2);
const chrome = spawn(binary, [
  "--headless", "--no-first-run", "--disable-dev-shm-usage", "--remote-debugging-pipe",
  "--user-data-dir=" + profile, "about:blank",
], {stdio:["ignore", "ignore", "pipe", "pipe", "pipe"]});
let stderr = "";
chrome.stderr.setEncoding("utf8").on("data", chunk => { stderr = (stderr + chunk).slice(-4000); });

let sequence = 0, received = "";
const pending = new Map();
chrome.stdio[4].setEncoding("utf8").on("data", chunk => {
  received += chunk;
  let end;
  while ((end = received.indexOf("\0")) >= 0) {
    const message = JSON.parse(received.slice(0, end));
    received = received.slice(end + 1);
    const reply = pending.get(message.id);
    if (!reply) continue;
    pending.delete(message.id);
    if (message.error) reply.reject(new Error(message.error.message));
    else reply.resolve(message.result);
  }
});
const exited = once(chrome, "exit");
chrome.on("exit", code => {
  for (const reply of pending.values()) reply.reject(new Error("Chrome exited (" + code + ")\n" + stderr));
});
function command(method, params = {}, sessionId) {
  return new Promise((resolve, reject) => {
    const id = ++sequence;
    pending.set(id, {resolve, reject});
    chrome.stdio[3].write(JSON.stringify({id, method, params, sessionId}) + "\0", error => {
      if (error) reject(error);
    });
  });
}
const deadline = setTimeout(() => {
  for (const reply of pending.values()) reply.reject(new Error("Chrome test timed out\n" + stderr));
}, 25_000);

async function runBrowser() {
  const {targetId} = await command("Target.createTarget", {url:"about:blank"});
  const {sessionId} = await command("Target.attachToTarget", {targetId, flatten:true});
  const call = (method, params) => command(method, params, sessionId);
  await call("Page.enable");
  await call("Page.addScriptToEvaluateOnNewDocument", {source:`
    globalThis.wire = {sent: [], received: []};
    const NativeSocket = WebSocket;
    globalThis.WebSocket = class extends NativeSocket {
      constructor(url, ...args) {
        super(url, ...args);
        this.addEventListener("message", e => wire.received.push(JSON.parse(e.data)));
      }
      send(data) {
        wire.sent.push(JSON.parse(data));
        return super.send(data);
      }
    };
  `});

  await call("Page.navigate", {url:base + "/"});
  const result = await call("Runtime.evaluate", {
    awaitPromise:true,
    returnByValue:true,
    expression:`(async () => {
      const check = (condition, message) => { if (!condition) throw Error(message); };
      const wait = async (condition, message) => {
        for (let attempt = 0; attempt < 250; attempt++) {
          const result = condition();
          if (result) return result;
          await new Promise(resolve => setTimeout(resolve, 20));
        }
        throw Error(message);
      };
      const add = await wait(() => document.querySelector("#new-task"), "client did not mount");
      const addInput = add.querySelector("input");
      await wait(() => !document.querySelector('[role="status"]').textContent, "initial fetch stalled");
      addInput.value = "first";
      add.requestSubmit();
      const row = await wait(() => document.querySelector("[data-task-id]"), "create did not render");
      const rowInput = row.querySelector("input");
      rowInput.focus();
      rowInput.value = "first draft 🌟";
      rowInput.setSelectionRange(4, 4);
      addInput.value = "second";
      add.requestSubmit();
      await wait(() => document.querySelectorAll("[data-task-id]").length === 2, "second create stalled");
      check(row === document.querySelector("[data-task-id]") && rowInput === document.activeElement &&
        rowInput.value === "first draft 🌟" && rowInput.selectionStart === 4, "keyed draft or focus lost");
      row.querySelector("form").requestSubmit();
      await wait(() => !document.querySelector('[role="status"]').textContent, "save reported an error");
      const item = "/api/tasks/" + row.dataset.taskId;
      for (let attempt = 0; attempt < 100; attempt++) {
        const updated = await (await fetch(item)).json();
        if (updated.title === "first draft 🌟") break;
        check(attempt < 99, "inline save did not reach the API");
        await new Promise(resolve => setTimeout(resolve, 20));
      }
      for (const entry of [...document.querySelectorAll("[data-task-id]")]) {
        const button = entry.querySelector('button[type="button"]');
        await wait(() => !button.disabled, "previous task operation stalled");
        button.click();
        await wait(() => !entry.isConnected, "inline delete did not remove the row");
      }
      return true;
    })()`,
  });
  assert(!result.exceptionDetails, result.exceptionDetails?.exception?.description);
  assert.equal(result.result.value, true);

  await call("Page.navigate", {url:base + "/board"});
  const live = await call("Runtime.evaluate", {
    awaitPromise:true,
    returnByValue:true,
    expression:`(async () => {
      const check = (condition, message) => { if (!condition) throw Error(message); };
      const wait = async (condition, message) => {
        for (let attempt = 0; attempt < 250; attempt++) {
          if (condition()) return;
          await new Promise(resolve => setTimeout(resolve, 20));
        }
        throw Error(message);
      };
      await wait(() => globalThis.wire?.received.length, "Live socket did not send its initial snapshot");
      check(typeof wire.received[0].html === "string", "missing initial snapshot");
      const root = document.querySelector("#instar-live");
      const heading = root.querySelector("h1");
      const input = document.createElement("input");
      input.name = "title";
      input.setAttribute("ins-input", "typed");
      input.setAttribute("ins-debounce", "40");
      root.append(input);
      for (const value of ["a", "ab"]) {
        input.value = value;
        input.dispatchEvent(new Event("input", {bubbles:true}));
      }
      await wait(() => wire.sent.some(msg => msg.event === "typed"), "debounced input was not sent");
      const inputEvents = wire.sent.filter(msg => msg.event === "typed");
      check(inputEvents.length === 1 && inputEvents[0].payload.value === "ab" &&
        inputEvents[0].payload.name === "title", "input was not coalesced");
      const nav = document.createElement("a");
      nav.href = "/board?tab=next";
      nav.setAttribute("ins-nav", "");
      root.append(nav);
      nav.click();
      check(location.search === "?tab=next" && wire.sent.at(-1).event === "navigate" &&
        wire.sent.at(-1).payload.query === "tab=next", "ins-nav did not push history");
      history.back();
      await wait(() => wire.sent.at(-1)?.event === "navigate" && wire.sent.at(-1).payload.query === "",
        "back did not emit a navigation event");
      const response = await fetch("/api/tasks", {method:"POST", headers:{"Content-Type":"application/json"},
        body:JSON.stringify({title:"🚟 & <task>"})});
      check(response.status === 201, "create failed during Live test");
      const task = await response.json();
      await wait(() => root.querySelector("li")?.textContent === task.title, "Live patch was not applied");
      check(Array.isArray(wire.received.at(-1).patch) && root.querySelector("h1") === heading,
        "Live update resent a snapshot or replaced the heading");
      check((await fetch("/api/tasks/" + task.id, {method:"DELETE"})).status === 204, "Live test cleanup failed");
      await wait(() => !root.querySelector("li"), "Live deletion did not patch the page");
      return true;
    })()`,
  });
  assert(!live.exceptionDetails, live.exceptionDetails?.exception?.description);
  assert.equal(live.result.value, true);
}

try {
  await runBrowser();
  console.log("PASS Chromium keyed editing, Live patches, debounced input and history navigation");
} finally {
  clearTimeout(deadline);
  chrome.kill();
  await exited;
}
