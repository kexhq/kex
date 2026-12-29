// The package as an embedder uses it: dist/ (assembled by scripts/build.sh
// from the wasm build), loaded by Node, every call crossing into the wasm
// module through ccall. `make test-wasm` runs this. Neither interpreter_test
// (the evaluator, driven from C++) nor wasm_repl_test (the C API, called from
// C++ natively) crosses that boundary, and from 0.4.0-rc.3 to rc.6 the package
// got a session of 0 there: every eval answered `__next_prime overflow`.
import { after, before, describe, it } from "node:test";
import assert from "node:assert/strict";
import { Kex } from "../dist/index.mjs";

const plain = (text) => text.replace(/\x1b\[[0-9;]*m/g, "");

describe("a Kex session", () => {
  let kex;
  before(async () => {
    kex = await Kex.create();
  });
  after(async () => {
    await kex.destroy();
  });

  it("evaluates an expression", async () => {
    assert.match(plain(await kex.eval("1 + 2")), /=> 3 : Integer/);
  });

  it("keeps a binding from one eval for the next", async () => {
    assert.match(plain(await kex.eval("let x = 1 + 2")), /=> 3 : Integer/);
    assert.match(plain(await kex.eval("x * 10")), /=> 30 : Integer/);
  });

  it("answers an error as a result", async () => {
    const answer = plain(await kex.eval("undefinedName + 1"));
    assert.match(answer, /error/);
    assert.match(answer, /undefinedName/);
    // and the session goes on
    assert.match(plain(await kex.eval("x + 1")), /=> 4 : Integer/);
  });

  // A browser has no synchronous SHA-256 to lend the module, so it brings its
  // own; to rc.6 it asked Node's, and no session started in a browser.
  it("hashes without the host's crypto", async () => {
    await kex.eval("using Digest");
    assert.match(
      plain(await kex.eval('Digest.sha256("abc")')),
      /ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad/);
  });

  it("completes a name", async () => {
    assert.ok((await kex.complete("IO.printL", 0, "IO.printL")).includes("IO.printLine"));
  });

  it("runs calls made together one after another", async () => {
    const [value, completions] = await Promise.all([
      kex.eval("x * 100"),
      kex.complete("IO.printL", 0, "IO.printL"),
    ]);
    assert.match(plain(value), /=> 300 : Integer/);
    assert.ok(completions.includes("IO.printLine"));
  });

  it("checks a program without running it", async () => {
    assert.deepEqual(await kex.check('main do\n  IO.printLine("a")\nend'), []);
    const [error, ...rest] = await kex.check("let hour -> Integer = DateTime.now.hour");
    assert.deepEqual(rest, []);
    assert.equal(error.severity, "error");
    assert.equal(error.code, "KEXEF-0001");
    assert.equal(error.line, 1);
  });

  // The compiler counts bytes: two for `á`, four for the emoji.
  it("places an error where JavaScript finds it in the source", async () => {
    const source = 'let twice(n: Integer) -> Integer = n * 2\n# á😀\nlet a = ["á😀", twice("á")]';
    const [error] = await kex.check(source);
    assert.equal(error.line, 3);
    const line = source.split("\n")[2];
    assert.ok(line.slice(error.column - 1).startsWith("twice") || line.slice(error.column - 1).startsWith('"á")'), line.slice(error.column - 1));
    assert.ok(/^(twice|"á")/.test(source.slice(error.startOffset, error.endOffset)));
  });

  it("states its version and banner", async () => {
    assert.match(await kex.version(), /^\d+\.\d+\.\d+/);
    assert.ok((await kex.banner()).length > 0);
  });
});

describe("a destroyed session", () => {
  it("refuses further calls", async () => {
    const kex = await Kex.create();
    await kex.destroy();
    await kex.destroy();
    await assert.rejects(kex.eval("1"), /destroyed/);
  });
});
