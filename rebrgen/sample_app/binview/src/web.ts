// The page: the tree on the left, the bytes on the right.
import { format_names, open_file } from "./formats.ts";
import type { Problem } from "./formats.ts";
import { find_byte } from "./tree.ts";
import type { TreeNode } from "./tree.ts";
import type { Range } from "./trace.ts";

const ROW_HEIGHT = 18;
const MAX_HEIGHT = 8_000_000; // browsers limit the height of an element
const PAGE = 500; // rows of the tree that are added at a time

const by_id = (id: string) => document.getElementById(id)!;
const tree = by_id("tree");
const hex = by_id("hex");
const rows = by_id("rows");
const space = by_id("space");

let bytes = new Uint8Array(0);
let marks: Range[] = [];
let root: TreeNode | null = null;
let selected: HTMLElement | null = null;

interface Item { element: HTMLElement; row: HTMLElement; node: TreeNode; open: (until?: number) => Item[] }
let root_item: Item | null = null;

function element(name: string, class_name = "", text = ""): HTMLElement {
    const made = document.createElement(name);
    made.className = class_name;
    made.textContent = text;
    return made;
}

// ---- bytes

const row_count = () => Math.ceil(bytes.length / 16);
const full_height = () => row_count() * ROW_HEIGHT;
/** more than 1 when the file is too long to give each row its own place */
const scale = () => Math.max(1, (full_height() - hex.clientHeight) / Math.max(1, MAX_HEIGHT - hex.clientHeight));

function is_marked(at: number): boolean {
    let low = 0;
    let high = marks.length;
    while (low < high) {
        const middle = (low + high) >> 1;
        if (marks[middle][1] <= at) {
            low = middle + 1;
        }
        else {
            high = middle;
        }
    }
    return low < marks.length && marks[low][0] <= at;
}

function draw_bytes(): void {
    const first = Math.min(Math.floor(hex.scrollTop * scale() / ROW_HEIGHT), Math.max(0, row_count() - 1));
    const count = Math.ceil(hex.clientHeight / ROW_HEIGHT) + 1;
    rows.style.top = `${hex.scrollTop}px`;
    rows.replaceChildren();
    for (let r = first; r < Math.min(first + count, row_count()); r++) {
        const line = element("div");
        const text = element("span");
        line.append(element("span", "offset", (r * 16).toString(16).padStart(8, "0") + "  "));
        for (let i = 0; i < 16; i++) {
            const at = r * 16 + i;
            if (at >= bytes.length) {
                line.append("   ");
                continue;
            }
            const value = bytes[at];
            const class_name = is_marked(at) ? "on" : "";
            const cell = element("b", class_name, value.toString(16).padStart(2, "0"));
            const letter = element("b", class_name, value >= 0x20 && value < 0x7f ? String.fromCharCode(value) : ".");
            cell.dataset.at = letter.dataset.at = String(at);
            line.append(cell, " ");
            text.append(letter);
        }
        line.append(" ", text);
        rows.append(line);
    }
}

function show_byte(at: number): void {
    const top = Math.floor(at / 16) * ROW_HEIGHT;
    const now = hex.scrollTop * scale();
    if (top < now || top + 2 * ROW_HEIGHT > now + hex.clientHeight) {
        hex.scrollTop = Math.max(0, top - 3 * ROW_HEIGHT) / scale();
    }
    draw_bytes();
}

// ---- tree

function select(item: Item, scroll_bytes: boolean): void {
    selected?.classList.remove("selected");
    selected = item.row;
    selected.classList.add("selected");
    marks = item.node.ranges();
    const size = marks.reduce((n, r) => n + r[1] - r[0], 0);
    by_id("status").textContent = `${item.node.name}: ${size} bytes`
        + (marks.length ? ` at 0x${marks[0][0].toString(16)}` : "") + (marks.length > 1 ? ` in ${marks.length} parts` : "");
    if (scroll_bytes && marks.length) {
        show_byte(marks[0][0]);
    }
    else {
        draw_bytes();
    }
}

function make_item(node: TreeNode): Item {
    const place = element("li");
    const row = element("div", "row");
    const toggle = element("span", "toggle", node.children ? "▸" : "");
    row.append(toggle, element("span", "", node.name));
    if (node.type) {
        row.append(element("span", "type", ` <${node.type}>`));
    }
    row.append(element("span", "", node.text ? `: ${node.text}` : ""));
    if (node.error) {
        row.append(element("span", "error", `  ${node.error}`));
    }
    place.append(row);

    let list: HTMLElement | null = null;
    let nodes: TreeNode[] = [];
    let more: HTMLElement | null = null;
    const items: Item[] = [];
    const add = (until: number) => {
        more?.remove();
        while (items.length < Math.min(until, nodes.length)) {
            const child = make_item(nodes[items.length]);
            items.push(child);
            list!.append(child.element);
        }
        if (items.length < nodes.length) {
            more = element("li", "row type", `... ${nodes.length - items.length} more`);
            more.addEventListener("click", () => add(items.length + PAGE));
            list!.append(more);
        }
    };
    const open = (until = 0) => {
        if (!list && node.children) {
            nodes = node.children();
            list = element("ul");
            place.append(list);
            add(PAGE);
            show_problems(); // rows under this one may have been decoded just now
        }
        if (list) {
            list.hidden = false;
            toggle.textContent = "▾";
        }
        if (until >= items.length) {
            add(until + 1);
        }
        return items;
    };
    const item: Item = { element: place, row, node, open };
    row.addEventListener("click", () => select(item, true));
    toggle.addEventListener("click", (event) => {
        if (node.children) {
            event.stopPropagation();
            if (list && !list.hidden) {
                list.hidden = true;
                toggle.textContent = "▸";
            }
            else {
                open();
            }
        }
    });
    row.addEventListener("dblclick", () => open());
    return item;
}

function select_byte(at: number, scroll_bytes: boolean): void {
    if (!root || !root_item) {
        return;
    }
    let item = root_item;
    for (const index of find_byte(root, at)) {
        item = item.open(index)[index];
    }
    select(item, scroll_bytes);
    item.row.scrollIntoView({ block: "nearest" });
}

// ---- file

let problems: Problem[] = [];
let shown_problems = 0;

function show_problems(): void {
    for (; shown_problems < problems.length; shown_problems++) {
        const problem = problems[shown_problems];
        const button = element("button", "", `${problem.where}, byte ${problem.at} (0x${problem.at.toString(16)}): ${problem.message}`);
        button.addEventListener("click", () => select_byte(Math.max(0, Math.min(problem.at, bytes.length) - 1), true));
        const line = element("div");
        line.append(button);
        by_id("problems").append(line);
    }
}

function show_file(name: string, data: Uint8Array): void {
    bytes = data;
    marks = [];
    selected = null;
    root = root_item = null;
    problems = [];
    shown_problems = 0;
    tree.replaceChildren();
    by_id("problems").replaceChildren();
    space.style.height = `${Math.min(full_height(), MAX_HEIGHT)}px`;
    hex.scrollTop = 0;
    draw_bytes();
    const opened = open_file(data);
    if (!opened) {
        by_id("status").textContent = `${name}: not one of ${format_names.join(", ")}`;
        return;
    }
    root = opened.root;
    problems = opened.problems;
    root_item = make_item(root);
    const list = element("ul");
    list.append(root_item.element);
    tree.append(list);
    root_item.open();
    show_problems();
    by_id("status").textContent = `${name}: ${opened.format}, ${bytes.length} bytes`;
}

async function open_blob(file: File): Promise<void> {
    try {
        show_file(file.name, new Uint8Array(await file.arrayBuffer()));
    }
    catch (e) {
        by_id("status").textContent = `${file.name}: ${(e as Error).message}`;
    }
}

by_id("file").addEventListener("change", (event) => {
    const file = (event.target as HTMLInputElement).files?.[0];
    if (file) {
        void open_blob(file);
    }
});
document.addEventListener("dragover", (event) => {
    event.preventDefault();
    document.body.classList.add("drag");
});
document.addEventListener("dragleave", () => document.body.classList.remove("drag"));
document.addEventListener("drop", (event) => {
    event.preventDefault();
    document.body.classList.remove("drag");
    const file = event.dataTransfer?.files[0];
    if (file) {
        void open_blob(file);
    }
});
hex.addEventListener("scroll", draw_bytes);
window.addEventListener("resize", draw_bytes);
rows.addEventListener("click", (event) => {
    const at = (event.target as HTMLElement).dataset.at;
    if (at !== undefined) {
        select_byte(Number(at), false);
    }
});
