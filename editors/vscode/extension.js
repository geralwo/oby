"use strict";

// The OBY language server, wired into VS Code.
//
// VS Code has no way to attach a language server to a language it does not
// know, so it needs a client extension, and this is that client: `oby --lsp`
// over stdio, JSON-RPC with Content-Length framing, nothing else. It is
// deliberately dependency-free — no build step, no npm packages — because the
// protocol surface the server implements is small: diagnostics, hover,
// definition, completion, document symbols and semantic tokens.
//
// See ../README.md for the server, and README.md for installing this.

const cp = require("child_process");
const vscode = require("vscode");

const LANGUAGE = "oby";

// The wire uses the LSP's enums, which start at 1; VS Code's start at 0, so
// every kind from the server shifts down one. Absent stays absent.
function vscodeKind(kind) {
  return typeof kind === "number" && kind > 0 ? kind - 1 : undefined;
}

function toRange(raw) {
  return new vscode.Range(
    raw.start.line,
    raw.start.character,
    raw.end.line,
    raw.end.character,
  );
}

function positionParams(document, position) {
  return {
    textDocument: { uri: document.uri.toString() },
    position: { line: position.line, character: position.character },
  };
}

class ObyClient {
  constructor(context) {
    this.context = context;
    this.proc = null;
    this.ready = Promise.resolve();
    this.nextId = 0;
    this.pending = new Map();
    this.stdout = Buffer.alloc(0);
    this.output = vscode.window.createOutputChannel("OBY Language Server");
    this.diagnostics = vscode.languages.createDiagnosticCollection(LANGUAGE);
    this.tokenEvents = new vscode.EventEmitter();
    context.subscriptions.push(this);
  }

  // -- lifecycle ----------------------------------------------------------

  // Providers and listeners are wired once; `start` can run many times.
  wire() {
    this.registerProviders();
    this.watchDocuments();
    this.context.subscriptions.push(
      vscode.workspace.onDidChangeConfiguration((event) => {
        if (event.affectsConfiguration(`${LANGUAGE}.languageServer`)) this.restart();
      }),
    );
  }

  start() {
    const config = vscode.workspace.getConfiguration(LANGUAGE);
    const binary = config.get("languageServer.path") || "oby";
    const args = config.get("languageServer.arguments") || ["--lsp"];
    const folder = (vscode.workspace.workspaceFolders || [])[0];
    const cwd = folder ? folder.uri.fsPath : undefined;

    this.output.appendLine(`starting ${binary} ${args.join(" ")}`);
    const proc = cp.spawn(binary, args, { cwd, stdio: ["pipe", "pipe", "pipe"] });
    this.proc = proc;
    // A replaced or disposed process must not touch the current client.
    proc.stdout.on("data", (chunk) => {
      if (this.proc === proc) this.feed(chunk);
    });
    proc.stderr.on("data", (chunk) => this.output.append(chunk.toString()));
    proc.on("error", (error) => {
      if (this.proc !== proc) return;
      this.output.appendLine(`server error: ${error.message}`);
      vscode.window.showErrorMessage(
        `OBY: cannot run "${binary}": ${error.message}. ` +
          `Set "oby.languageServer.path" and "oby.languageServer.arguments" ` +
          `to the binary — see the extension's README.`,
      );
      this.failPending("the oby language server did not start");
    });
    proc.on("exit", (code, signal) => {
      if (this.proc !== proc) return;
      this.output.appendLine(`server exited (code ${code}, signal ${signal})`);
      this.failPending("oby --lsp exited");
    });

    this.ready = this.initialize(folder);
    return this.ready;
  }

  restart() {
    if (!this.proc) return; // disposed, or never started
    const previous = this.proc;
    this.proc = null;
    previous.kill();
    this.stdout = Buffer.alloc(0);
    this.ready = this.start();
  }

  dispose() {
    const proc = this.proc;
    if (!proc) return;
    const stop = () => setTimeout(() => proc.kill(), 200);
    this.request("shutdown").then(stop, stop);
    this.proc = null;
  }

  failPending(message) {
    for (const pending of this.pending.values()) pending.reject(new Error(message));
    this.pending.clear();
  }

  // -- the protocol -------------------------------------------------------

  write(message) {
    if (!this.proc || !this.proc.stdin.writable) return;
    const body = Buffer.from(JSON.stringify(message), "utf8");
    this.proc.stdin.write(`Content-Length: ${body.length}\r\n\r\n`);
    this.proc.stdin.write(body);
  }

  request(method, params) {
    const id = ++this.nextId;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      this.write({ jsonrpc: "2.0", id, method, params });
    });
  }

  notify(method, params) {
    this.write({ jsonrpc: "2.0", method, params });
  }

  feed(chunk) {
    this.stdout = Buffer.concat([this.stdout, chunk]);
    for (;;) {
      const headerEnd = this.stdout.indexOf("\r\n\r\n");
      if (headerEnd < 0) return;
      const header = this.stdout.subarray(0, headerEnd).toString("ascii");
      const match = /Content-Length:\s*(\d+)/i.exec(header);
      if (!match) {
        this.stdout = this.stdout.subarray(headerEnd + 4);
        continue;
      }
      const length = Number(match[1]);
      if (this.stdout.length < headerEnd + 4 + length) return;
      const body = this.stdout.subarray(headerEnd + 4, headerEnd + 4 + length);
      this.stdout = this.stdout.subarray(headerEnd + 4 + length);
      this.receive(JSON.parse(body.toString("utf8")));
    }
  }

  receive(message) {
    if (message.id !== undefined && message.method !== undefined) {
      // A server-to-client request; this server sends none.
      this.write({
        jsonrpc: "2.0",
        id: message.id,
        error: { code: -32601, message: `not handled: ${message.method}` },
      });
      return;
    }
    if (message.id !== undefined) {
      const pending = this.pending.get(message.id);
      if (!pending) return;
      this.pending.delete(message.id);
      if (message.error) pending.reject(new Error(message.error.message));
      else pending.resolve(message.result);
      return;
    }
    if (message.method === "textDocument/publishDiagnostics") {
      this.publish(message.params);
    }
  }

  publish(params) {
    const diagnostics = (params.diagnostics || []).map((raw) => {
      const severity =
        typeof raw.severity === "number"
          ? raw.severity - 1
          : vscode.DiagnosticSeverity.Error;
      const diagnostic = new vscode.Diagnostic(toRange(raw.range), raw.message, severity);
      if (raw.source) diagnostic.source = raw.source;
      return diagnostic;
    });
    this.diagnostics.set(vscode.Uri.parse(params.uri), diagnostics);
  }

  // -- setup --------------------------------------------------------------

  async initialize(folder) {
    const root = folder ? folder.uri.toString() : null;
    const result = await this.request("initialize", {
      processId: process.pid,
      rootUri: root,
      workspaceFolders: folder ? [{ uri: root, name: folder.name }] : null,
      capabilities: {
        textDocument: {
          synchronization: { dynamicRegistration: false, willSave: false, didSave: false },
          hover: { contentFormat: ["markdown", "plaintext"] },
          definition: {},
          completion: { completionItem: { snippetSupport: false } },
          documentSymbol: { hierarchicalDocumentSymbolSupport: true },
          semanticTokens: {
            requests: { range: false, full: true },
            tokenTypes: [
              "type",
              "parameter",
              "variable",
              "property",
              "function",
              "method",
              "enumMember",
              "regexp",
              "operator",
            ],
            tokenModifiers: ["declaration", "static", "readonly", "defaultLibrary"],
            formats: ["relative"],
          },
        },
        workspace: { workspaceFolders: true, configuration: false },
      },
    });
    this.notify("initialized", {});

    const provider = result?.capabilities?.semanticTokensProvider;
    if (provider?.legend && !this.tokensRegistered) {
      this.tokensRegistered = true;
      const legend = new vscode.SemanticTokensLegend(
        provider.legend.tokenTypes,
        provider.legend.tokenModifiers,
      );
      this.context.subscriptions.push(
        vscode.languages.registerDocumentSemanticTokensProvider(
          { language: LANGUAGE },
          {
            onDidChangeSemanticTokens: this.tokenEvents.event,
            provideDocumentSemanticTokens: async (document) => {
              const tokens = await this.request("textDocument/semanticTokens/full", {
                textDocument: { uri: document.uri.toString() },
              });
              if (!tokens || !tokens.data) return null;
              return new vscode.SemanticTokens(new Uint32Array(tokens.data), tokens.resultId);
            },
          },
          legend,
        ),
      );
    }

    // Documents that were already open when the extension activated (or when
    // a previous server connection stopped).
    for (const document of vscode.workspace.textDocuments) {
      if (document.languageId === LANGUAGE) this.didOpen(document);
    }
  }

  // -- features -----------------------------------------------------------

  registerProviders() {
    const selector = { language: LANGUAGE };
    const subscriptions = this.context.subscriptions;

    subscriptions.push(
      vscode.languages.registerHoverProvider(selector, {
        provideHover: async (document, position) => {
          const hover = await this.request(
            "textDocument/hover",
            positionParams(document, position),
          );
          if (!hover || !hover.contents) return null;
          const text =
            typeof hover.contents === "string" ? hover.contents : hover.contents.value;
          return text === undefined ? null : new vscode.Hover(new vscode.MarkdownString(text));
        },
      }),
    );

    subscriptions.push(
      vscode.languages.registerDefinitionProvider(selector, {
        provideDefinition: async (document, position) => {
          const location = await this.request(
            "textDocument/definition",
            positionParams(document, position),
          );
          if (!location || !location.uri) return null;
          return new vscode.Location(vscode.Uri.parse(location.uri), toRange(location.range));
        },
      }),
    );

    subscriptions.push(
      vscode.languages.registerCompletionItemProvider(
        selector,
        {
          provideCompletionItems: async (document, position) => {
            const items = await this.request(
              "textDocument/completion",
              positionParams(document, position),
            );
            if (!Array.isArray(items)) return undefined;
            return items.map((item) => new vscode.CompletionItem(item.label, vscodeKind(item.kind)));
          },
        },
        ".",
        ":",
      ),
    );

    subscriptions.push(
      vscode.languages.registerDocumentSymbolProvider(selector, {
        provideDocumentSymbols: async (document) => {
          const symbols = await this.request("textDocument/documentSymbol", {
            textDocument: { uri: document.uri.toString() },
          });
          if (!Array.isArray(symbols)) return undefined;
          return symbols.map((symbol) => this.symbol(symbol));
        },
      }),
    );
  }

  // A hierarchical DocumentSymbol, or the flat SymbolInformation shape the
  // server sends clients that cannot take one.
  symbol(raw) {
    const range = toRange(raw.range || raw.location.range);
    const symbol = new vscode.DocumentSymbol(
      raw.name,
      raw.detail || "",
      vscodeKind(raw.kind) ?? vscode.SymbolKind.Variable,
      range,
      toRange(raw.selectionRange || raw.range || raw.location.range),
    );
    if (Array.isArray(raw.children)) {
      symbol.children = raw.children.map((child) => this.symbol(child));
    }
    return symbol;
  }

  // -- document sync ------------------------------------------------------

  watchDocuments() {
    this.context.subscriptions.push(
      vscode.workspace.onDidOpenTextDocument((document) => {
        if (document.languageId === LANGUAGE) this.didOpen(document);
      }),
      vscode.workspace.onDidChangeTextDocument((event) => {
        if (event.document.languageId === LANGUAGE) this.didChange(event.document);
      }),
      vscode.workspace.onDidCloseTextDocument((document) => {
        if (document.languageId === LANGUAGE) this.didClose(document);
      }),
    );
  }

  didOpen(document) {
    this.ready.then(() =>
      this.notify("textDocument/didOpen", {
        textDocument: {
          uri: document.uri.toString(),
          languageId: LANGUAGE,
          version: document.version,
          text: document.getText(),
        },
      }),
    );
  }

  didChange(document) {
    // The server is full-sync (`textDocumentSync: 1`), so each change carries
    // the whole text.
    this.ready.then(() =>
      this.notify("textDocument/didChange", {
        textDocument: { uri: document.uri.toString(), version: document.version },
        contentChanges: [{ text: document.getText() }],
      }),
    );
    this.tokenEvents.fire();
  }

  didClose(document) {
    this.ready.then(() =>
      this.notify("textDocument/didClose", {
        textDocument: { uri: document.uri.toString() },
      }),
    );
  }
}

let client = null;

function activate(context) {
  client = new ObyClient(context);
  client.wire();
  return client.start();
}

function deactivate() {
  if (client) client.dispose();
  client = null;
}

module.exports = { activate, deactivate };
