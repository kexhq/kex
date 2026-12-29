// Type definitions for @kexhq/kex

/** Extra options forwarded to the underlying Emscripten module factory. */
export interface KexModuleOptions {
  locateFile?: (path: string, prefix: string) => string;
  [key: string]: unknown;
}

/** A place in the source given to `check`, counted as JavaScript counts. */
export interface KexPlace {
  /** `<stdin>`, or the file of a module the program uses. */
  file: string;
  /** From 1. */
  line: number;
  /** From 1, in UTF-16 units. */
  column: number;
  /** Index into the source string, where the compiler knows the span. */
  startOffset?: number;
  /** Exclusive. */
  endOffset?: number;
}

/** An error or a warning, as `kex -C --json` gives it. */
export interface KexDiagnostic extends KexPlace {
  severity: "error" | "warning";
  message: string;
  /** For example `KEXET-0107`. */
  code?: string;
  /** The code's page on oops.kex.run. */
  url?: string;
  endLine?: number;
  endColumn?: number;
  /** Shown beside the underlined span. */
  label?: string;
  /** Other places the message is about. */
  labels?: (KexPlace & { message: string })[];
  hint?: string;
  notes?: (KexPlace & { message: string })[];
}

/**
 * A Kex REPL session backed by the wasm interpreter. Internal state (the
 * Emscripten module and the C-side session handle) is fully private —
 * construct instances via Kex.create(), not `new Kex(...)`.
 *
 * Every method is asynchronous, and the calls made on one session run one
 * after another, in the order they were made.
 */
export class Kex {
  private constructor(module: unknown, session: number);

  /** Creates a new, independent Kex REPL session backed by the wasm interpreter. */
  static create(moduleOptions?: KexModuleOptions): Promise<Kex>;

  /**
   * Evaluates one chunk of Kex source against this session's persistent
   * interpreter state. State (`let`/`var` bindings, spawned processes)
   * persists across calls on the same session, like a real REPL.
   *
   * Multi-line `do ... end` blocks must be accumulated into one string by
   * the caller before calling eval — see web/index.html in the main repo
   * for the exact `countBlocks()` logic the real REPL uses.
   *
   * The returned string already contains ANSI color escape codes (matching
   * the native CLI's REPL exactly) — render it through a real terminal
   * emulator (e.g. xterm.js) rather than stripping them, unless you
   * specifically want plain text.
   */
  eval(source: string): Promise<string>;

  /**
   * Checks a whole program without running it, as `kex -C` does, and
   * resolves to its errors and warnings: an empty list when there are none.
   * What this session has evaluated is not seen, and does not change.
   */
  check(source: string): Promise<KexDiagnostic[]>;

  /**
   * Tab completion, reusing the same logic the native REPL's readline
   * integration uses. `line` is the current input line, `start` is the
   * index where the word under the cursor begins, `text` is that word
   * itself. Resolves to the list of completions (already rewritten to what
   * should be inserted in place of `text`).
   */
  complete(line: string, start: number, text: string): Promise<string[]>;

  /**
   * Frees this session's underlying interpreter state, after the calls
   * already made on it. Safe to call more than once.
   */
  destroy(): Promise<void>;

  /** The REPL banner with version info, matching the native CLI exactly. */
  banner(): Promise<string>;

  /** Kex version string (e.g. "0.2.0"). */
  version(): Promise<string>;
}
