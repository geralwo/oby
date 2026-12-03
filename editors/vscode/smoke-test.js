"use strict";

// Drives extension.js against the real `oby --lsp` through a stub of the
// VS Code API, so the client can be checked without a VS Code window:
//
//   node editors/vscode/smoke-test.js [path/to/oby]
//
// Each feature is exercised end to end (the request goes out, the server
// answers, the result is mapped) and the checks are printed one per line.

const assert = require("assert");
const fs = require("fs");
const path = require("path");

const ROOT = path.resolve(__dirname, "..", "..");
const BINARY = process.argv[2] || path.join(ROOT, "build", "oby");
const SAMPLE = path.join(ROOT, "tests", "literal_fit_test.oby");
const ERROR_SAMPLE = path.join(ROOT, "tests", "arith_error.oby");

// ---------------------------------------------------------------- vscode stub

class Uri {
  constructor(fsPath) {
    this.fsPath = fsPath;
  }
  toString() {
    return `file://${this.fsPath}`;
  }
  static file(fsPath) {
    return new Uri(fsPath);
  }
  static parse(value) {
    return new Uri(value.startsWith("file://") ? value.slice("file://".length) : value);
  }
}

class Position {
  constructor(line, character) {
    this.line = line;
    this.character = character;
  }
}

class Range {
  constructor(startLine, startCharacter, endLine, endCharacter) {
    this.start = new Position(startLine, startCharacter);
    this.end = new Position(endLine, endCharacter);
  }
}

class Hover {
  constructor(contents) {
    this.contents = contents;
  }
}

class MarkdownString {
  constructor(value) {
    this.value = value;
  }
}

class Location {
  constructor(uri, range) {
    this.uri = uri;
    this.range = range;
  }
}

class CompletionItem {
  constructor(label, kind) {
    this.label = label;
    this.kind = kind;
  }
}

class Diagnostic {
  constructor(range, message, severity) {
    this.range = range;
    this.message = message;
    this.severity = severity;
  }
}

class DocumentSymbol {
  constructor(name, detail, kind, range, selectionRange) {
    this.name = name;
    this.detail = detail;
    this.kind = kind;
    this.range = range;
    this.selectionRange = selectionRange;
    this.children = [];
  }
}

class SemanticTokens {
  constructor(data, resultId) {
    this.data = data;
    this.resultId = resultId;
  }
}

class SemanticTokensLegend {
  constructor(tokenTypes, tokenModifiers) {
    this.tokenTypes = tokenTypes;
    this.tokenModifiers = tokenModifiers;
  }
}

class EventEmitter {
  constructor() {
    this.listeners = [];
  }
  get event() {
    return (listener) => {
      this.listeners.push(listener);
      return { dispose() {} };
    };
  }
  fire(value) {
    for (const listener of this.listeners) listener(value);
  }
}

const diagnosticSets = [];
const registered = {};
const toasts = [];
const emitters = {
  open: new EventEmitter(),
  change: new EventEmitter(),
  close: new EventEmitter(),
  config: new EventEmitter(),
};

const vscode = {
  Uri,
  Position,
  Range,
  Hover,
  MarkdownString,
  Location,
  CompletionItem,
  Diagnostic,
  DiagnosticSeverity: { Error: 0, Warning: 1, Information: 2, Hint: 3 },
  DocumentSymbol,
  SymbolKind: { Function: 11, Variable: 12 },
  SemanticTokens,
  SemanticTokensLegend,
  EventEmitter,
  languages: {
    createDiagnosticCollection: () => ({
      set: (uri, diagnostics) => diagnosticSets.push({ uri, diagnostics }),
      dispose() {},
    }),
    registerHoverProvider: (selector, provider) => {
      registered.hover = provider;
      return { dispose() {} };
    },
    registerDefinitionProvider: (selector, provider) => {
      registered.definition = provider;
      return { dispose() {} };
    },
    registerCompletionItemProvider: (selector, provider) => {
      registered.completion = provider;
      return { dispose() {} };
    },
    registerDocumentSymbolProvider: (selector, provider) => {
      registered.symbols = provider;
      return { dispose() {} };
    },
    registerDocumentSemanticTokensProvider: (selector, provider) => {
      registered.tokens = provider;
      return { dispose() {} };
    },
  },
  workspace: {
    workspaceFolders: [{ uri: Uri.file(ROOT), name: "oby" }],
    textDocuments: [],
    getConfiguration: () => ({
      get: (key) => {
        if (key === "languageServer.path") return BINARY;
        if (key === "languageServer.arguments") return ["--lsp"];
        return undefined;
      },
    }),
    onDidOpenTextDocument: emitters.open.event,
    onDidChangeTextDocument: emitters.change.event,
    onDidCloseTextDocument: emitters.close.event,
    onDidChangeConfiguration: emitters.config.event,
  },
  window: {
    createOutputChannel: () => ({ append() {}, appendLine() {}, show() {}, dispose() {} }),
    showErrorMessage: (message) => toasts.push(message),
  },
};

const load = require("module")._load;
require("module")._load = function (request, parent, isMain) {
  if (request === "vscode") return vscode;
  return load.call(this, request, parent, isMain);
};

// ------------------------------------------------------------------- helpers

function document(file) {
  let text = fs.readFileSync(file, "utf8");
  return {
    uri: Uri.file(file),
    languageId: "oby",
    version: 1,
    getText: () => text,
    setText: (next) => {
      text = next;
    },
  };
}

function waitFor(predicate, what) {
  const started = Date.now();
  return new Promise((resolve, reject) => {
    const poll = () => {
      if (predicate()) return resolve(true);
      if (Date.now() - started > 10000) return reject(new Error(`timed out waiting for ${what}`));
      setTimeout(poll, 50);
    };
    poll();
  });
}

// Settles a promise to its value, or to undefined when it fails, so one
// broken feature reports one failed check instead of aborting the run.
async function ok(promise) {
  try {
    return await promise;
  } catch {
    return undefined;
  }
}

let failures = 0;
function check(name, condition, detail) {
  if (condition) {
    console.log(`  ok  ${name}`);
  } else {
    failures++;
    console.log(`  FAIL  ${name}${detail !== undefined ? ` — ${JSON.stringify(detail)}` : ""}`);
  }
}

// ---------------------------------------------------------------------- test

async function main() {
  assert.ok(fs.existsSync(BINARY), `no binary at ${BINARY} (run bash compile.sh)`);
  const extension = require(path.join(__dirname, "extension.js"));
  const lines = fs.readFileSync(SAMPLE, "utf8").split("\n");
  const lineOf = (needle) => lines.findIndex((line) => line.includes(needle));

  // A document already open when the extension activates exercises the
  // "replay what is open" path.
  const first = document(SAMPLE);
  vscode.workspace.textDocuments.push(first);
  const context = { subscriptions: [] };
  await extension.activate(context);
  console.log("activated");

  const opened = await ok(
    waitFor(
      () => diagnosticSets.some((entry) => entry.uri.fsPath === first.uri.fsPath),
      "diagnostics for the opened document",
    ),
  );
  const clean = diagnosticSets.find((entry) => entry.uri.fsPath === first.uri.fsPath);
  check(
    "diagnostics: a clean file reports none",
    opened === true && clean !== undefined && clean.diagnostics.length === 0,
    clean && clean.diagnostics,
  );

  // Changing a server setting restarts the connection: a second process comes
  // up, replays the open document, and reports its diagnostics again.
  const setsBeforeRestart = diagnosticSets.length;
  emitters.config.fire({ affectsConfiguration: (key) => key.startsWith("oby.") });
  const restarted = await ok(
    waitFor(
      () =>
        diagnosticSets.length > setsBeforeRestart &&
        diagnosticSets.at(-1).uri.fsPath === first.uri.fsPath,
      "diagnostics from the restarted server",
    ),
  );
  check("settings change: the connection restarts", restarted === true);

  const byteLine = lineOf("short := byte(5)");
  const hover = await ok(
    registered.hover.provideHover(first, new Position(byteLine, lines[byteLine].indexOf("byte") + 1)),
  );
  check("hover: resolved type", hover && /byte/.test(hover.contents.value), hover);

  const callLine = lineOf("check(f(41)");
  const declLine = lineOf("f := (uint n)");
  const definition = await ok(
    registered.definition.provideDefinition(
      first,
      new Position(callLine, lines[callLine].indexOf("f(41")),
    ),
  );
  check(
    "definition: call to its declaration",
    definition instanceof Location &&
      definition.uri.fsPath === first.uri.fsPath &&
      definition.range.start.line === declLine &&
      definition.range.start.character === 0,
    definition,
  );

  const staticLine = lineOf("uint64::to_str");
  const completion = await ok(
    registered.completion.provideCompletionItems(
      first,
      new Position(staticLine, lines[staticLine].indexOf("::") + 2),
    ),
  );
  check(
    "completion: statics after `::`",
    Array.isArray(completion) && completion.some((item) => item.label === "to_str"),
    completion,
  );

  const symbols = await ok(registered.symbols.provideDocumentSymbols(first));
  const checkSymbol = Array.isArray(symbols)
    ? symbols.find((symbol) => symbol.name === "check")
    : undefined;
  check(
    "symbols: outline with mapped kinds",
    checkSymbol &&
      checkSymbol.kind === vscode.SymbolKind.Function &&
      Array.isArray(checkSymbol.children),
    symbols && symbols.map((symbol) => symbol.name),
  );

  const tokens = await ok(registered.tokens.provideDocumentSemanticTokens(first));
  const data = tokens ? Array.from(tokens.data) : [];
  const firstToken = { line: data[0], start: data[1], length: data[2], type: data[3], modifiers: data[4] };
  const tokenText = lines[firstToken.line]?.substr(firstToken.start, firstToken.length);
  check(
    "semantic tokens: first token is the first declaration",
    firstToken.type === 4 && firstToken.modifiers === 1 && tokenText === "check",
    { ...firstToken, tokenText },
  );

  // A change is full-sync: send text the server reports an error in and
  // expect diagnostics for this very document, with the severity mapped.
  first.setText(fs.readFileSync(ERROR_SAMPLE, "utf8"));
  first.version++;
  emitters.change.fire({ document: first });
  const errored = await ok(
    waitFor(
      () =>
        diagnosticSets.some(
          (entry) =>
            entry.uri.fsPath === first.uri.fsPath &&
            entry.diagnostics.some(
              (diagnostic) => diagnostic.severity === vscode.DiagnosticSeverity.Error,
            ),
        ),
      "an error diagnostic after the change",
    ),
  );
  const last = diagnosticSets.filter((entry) => entry.uri.fsPath === first.uri.fsPath).at(-1);
  check(
    "diagnostics: a change re-checks (severity mapped)",
    errored === true &&
      last.diagnostics[0].severity === vscode.DiagnosticSeverity.Error &&
      /cannot apply/.test(last.diagnostics[0].message),
    last && last.diagnostics[0] && last.diagnostics[0].message,
  );

  check("no error toasts", toasts.length === 0, toasts);

  extension.deactivate();
  await new Promise((resolve) => setTimeout(resolve, 400));
  console.log(failures === 0 ? "all checks passed" : `${failures} check(s) failed`);
  process.exit(failures === 0 ? 0 : 1);
}

main().catch((error) => {
  console.error(`smoke test aborted: ${error.stack || error}`);
  process.exit(1);
});