import assert from "node:assert/strict";

// Minimal DOM surface used by the generated module. Keep node identity and
// child order observable across insertions, moves, and removals.
class Node {
    children = [];
    parentNode = null;
    listeners = new Map();
    constructor(tag, data) {
        this.tag = tag;
        this.data = data;
    }
    get firstChild() { return this.children[0] ?? null; }
    get nextSibling() {
        const siblings = this.parentNode?.children ?? [];
        return siblings[siblings.indexOf(this) + 1] ?? null;
    }
    insertBefore(child, before) {
        if (child === before) return child;
        child.remove();
        const index = before === null ? this.children.length : this.children.indexOf(before);
        assert(index >= 0);
        this.children.splice(index, 0, child);
        child.parentNode = this;
        return child;
    }
    append(...children) {
        for (const child of children) this.insertBefore(child, null);
    }
    remove() {
        if (!this.parentNode) return;
        const siblings = this.parentNode.children;
        siblings.splice(siblings.indexOf(this), 1);
        this.parentNode = null;
    }
    setAttribute() {}
    addEventListener(name, fn) { this.listeners.set(name, fn); }
    removeEventListener(name) { this.listeners.delete(name); }
}

const root = new Node("root");
globalThis.document = {
    querySelector(selector) { assert.equal(selector, "#app"); return root; },
    createElement: tag => new Node(tag),
    createTextNode: data => new Node("#text", data),
    createComment: data => new Node("#comment", data),
    createDocumentFragment: () => new Node("#fragment"),
};

await import("./program.mjs");

const main = root.firstChild;
assert.equal(main.tag, "main");
const [list, button] = main.children;
assert.equal(list.tag, "ul");
assert.equal(button.tag, "button");
const rows = () => list.children.filter(child => child.tag === "li");
const labels = () => rows().map(row => row.firstChild.data);
assert.deepEqual(labels(), ["apple", "pear"]);
const [apple, pear] = rows();
const click = () => button.listeners.get("click")({target: button});

click();
assert.deepEqual(labels(), ["PEAR", "APPLE", "plum"]);
assert.equal(rows()[0], pear);
assert.equal(rows()[1], apple);
const plum = rows()[2];

click();
assert.deepEqual(labels(), ["apple"]);
assert.equal(rows()[0], apple);
assert.equal(pear.parentNode, null);
assert.equal(plum.parentNode, null);
