// Makes gen/*.ts from the definitions and dist/binview.html from src and gen.
// usage: node build.mjs   (EBM_TOOL_DIR: the directory of ebmgen and ebm2ts)
import { spawnSync } from "node:child_process";
import { mkdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { stripTypeScriptTypes } from "node:module";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const root = resolve(here, "../../..");
const tools = process.env.EBM_TOOL_DIR ?? join(root, "rebrgen/tool");
const gen = join(here, "gen");
const dist = join(here, "dist");

function run(tool, args) {
    const done = spawnSync(join(tools, tool), args, { encoding: "utf8", env: { ...process.env, BRGEN_DIR: root } });
    if (done.error || done.status !== 0) {
        throw new Error(`${tool} ${args.join(" ")} failed: ${done.error ?? done.stderr}`);
    }
}

/** F2: ebmgen refuses example/zip.bgn because of the function localHeader, which this application does not call */
function definition_of(name) {
    const path = join(root, "example", `${name}.bgn`);
    if (name !== "zip") {
        return path;
    }
    const source = readFileSync(path, "utf8");
    const reduced = source.replace(/ {4}fn localHeader\(\) -> Section:\r?\n(?: {8}.*\r?\n)+/, "");
    if (reduced === source) {
        throw new Error("zip.bgn has changed: localHeader is not there, use the file as it is");
    }
    const copy = join(gen, "zip.bgn");
    writeFileSync(copy, reduced);
    return copy;
}

/** Joins the modules into one script. Each keeps its own scope: the generated ones have names in common. */
function bundle(entry) {
    const done = new Map();
    const out = [];
    const add = (path) => {
        if (done.has(path)) {
            return done.get(path);
        }
        const id = `m${done.size}`;
        done.set(path, id);
        let code = stripTypeScriptTypes(readFileSync(path, "utf8"));
        const heads = [];
        code = code.replace(/^import (?:\* as (\w+)|\{([^}]*)\}) from "(\.[^"]+)";$/gm, (_, all, some, from) => {
            const other = add(resolve(dirname(path), from));
            heads.push(`const ${all ?? `{${some}}`} = ${other};`);
            return "";
        });
        const names = [];
        code = code.replace(/^export (?=(?:const|class|function) (\w+))/gm, (_, name) => {
            names.push(name);
            return "";
        });
        if (/^\s*(import|export)\b/m.test(code)) {
            throw new Error(`${path}: an import or export that the bundler does not know`);
        }
        out.push(`const ${id} = (() => {\n${heads.join("\n")}\n${code}\nreturn { ${names.join(", ")} };\n})();`);
        return id;
    };
    add(entry);
    return out.join("\n");
}

rmSync(gen, { recursive: true, force: true });
rmSync(dist, { recursive: true, force: true });
mkdirSync(gen);
mkdirSync(dist);
for (const name of ["png", "gif", "zip", "elf", "wasm"]) {
    const ebm = join(gen, `${name}.ebm`);
    const file = join(gen, `${name}.ts`);
    run("ebmgen", ["-i", definition_of(name), "-o", ebm]);
    run("ebm2ts", ["--trace", "--use-bigint", "-i", ebm, "-o", file]);
}

const page = readFileSync(join(here, "src/page.html"), "utf8");
const script = bundle(join(here, "src/web.ts")).replaceAll("</script", "<\\/script");
writeFileSync(join(dist, "binview.html"), page.replace("/*SCRIPT*/", () => `"use strict";\n${script}`));
console.log("made gen/*.ts and dist/binview.html");
