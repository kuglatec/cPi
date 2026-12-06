// cpi extension bridge: loads pi extensions (packages, -e paths, builtin:mcp) with pi's own
// resource loader and ExtensionRunner, and talks JSONL with the C core over stdin/stdout.
//
// C -> host:  {id, type, ...}            host -> C: {id, type:"result", ok, data|error}
// host -> C:  {id:"h<n>", type:"call", method, params}   C -> host: {id, type:"result", data}
// host -> C:  {type:"notify", method, params}            (fire and forget)
import { existsSync, readdirSync, statSync } from "node:fs";
import { join } from "node:path";
import { pathToFileURL } from "node:url";

const log = (...a) => process.stderr.write(`[cpi-bridge] ${a.join(" ")}\n`);

function findPiPackage() {
	if (process.env.PI_PACKAGE_DIR && existsSync(join(process.env.PI_PACKAGE_DIR, "dist/index.js"))) return process.env.PI_PACKAGE_DIR;
	for (const agent of [process.env.PI_CODING_AGENT_DIR, join(process.env.HOME, ".pi/agent")]) {
	if (!agent) continue;
	const rel = join(agent, "install/releases");
	if (existsSync(rel)) {
		const dirs = readdirSync(rel)
			.map((d) => join(rel, d, "node_modules/@earendil-works/pi-coding-agent"))
			.filter((d) => existsSync(join(d, "dist/index.js")))
			.sort((a, b) => statSync(b).mtimeMs - statSync(a).mtimeMs);
		if (dirs.length) return dirs[0];
	}
	}
	throw new Error("pi is not installed; the extension bridge needs pi's runtime (install pi or set PI_PACKAGE_DIR)");
}

const pi = await import(pathToFileURL(join(findPiPackage(), "dist/index.js")).href);
const { DefaultResourceLoader, SettingsManager, SessionManager, ModelRuntime, ModelRegistry, ExtensionRunner } = pi;

// ---------------------------------------------------------------- JSONL transport
let buf = "";
const pending = new Map();
let nextId = 1;
const handlers = {};
function send(obj) {
	process.stdout.write(`${JSON.stringify(obj)}\n`);
}
function call(method, params) {
	const id = `h${nextId++}`;
	send({ id, type: "call", method, params });
	return new Promise((resolve) => pending.set(id, resolve));
}
function notify(method, params) {
	send({ type: "notify", method, params });
}
process.stdin.setEncoding("utf8");
process.stdin.on("data", (chunk) => {
	buf += chunk;
	let nl;
	while ((nl = buf.indexOf("\n")) >= 0) {
		const line = buf.slice(0, nl).replace(/\r$/, "");
		buf = buf.slice(nl + 1);
		if (!line) continue;
		let msg;
		try {
			msg = JSON.parse(line);
		} catch {
			continue;
		}
		if (msg.type === "result" && pending.has(msg.id)) {
			pending.get(msg.id)(msg.data);
			pending.delete(msg.id);
			continue;
		}
		const h = handlers[msg.type];
		if (!h) {
			send({ id: msg.id, type: "result", ok: false, error: `unknown request ${msg.type}` });
			continue;
		}
		Promise.resolve()
			.then(() => h(msg))
			.then((data) => send({ id: msg.id, type: "result", ok: true, data: data ?? null }))
			.catch((e) => send({ id: msg.id, type: "result", ok: false, error: e?.stack || String(e) }));
	}
});
process.stdin.on("end", () => process.exit(0));

// ---------------------------------------------------------------- state
let runner;
let state = {}; // mirrored from C: model, thinking, idle, activeTools, systemPrompt, sessionName
const abortControllers = new Map();

function openSession(file, cwd) {
	try {
		if (file && existsSync(file)) return SessionManager.open(file, undefined, cwd);
	} catch (e) {
		log("session open failed:", e.message);
	}
	return SessionManager.inMemory(cwd);
}

const ui = {
	select: (title, options, opts) => call("ui.select", { title, options, opts: { timeout: opts?.timeout } }),
	confirm: (title, message, opts) => call("ui.confirm", { title, message, opts: { timeout: opts?.timeout } }),
	input: (title, placeholder, opts) => call("ui.input", { title, placeholder, opts: { timeout: opts?.timeout } }),
	editor: (title, prefill) => call("ui.input", { title, placeholder: prefill }),
	notify: (message, type) => notify("ui.notify", { message, type: type ?? "info" }),
	onTerminalInput: () => () => {},
	setStatus: (key, text) => notify("ui.setStatus", { key, text }),
	setWorkingMessage: (message) => notify("ui.setWorkingMessage", { message }),
	setWorkingVisible: () => {},
	setWorkingIndicator: () => {},
	setHiddenThinkingLabel: () => {},
	setWidget: (key, content) => notify("ui.setWidget", { key, content: Array.isArray(content) ? content : undefined }),
	setFooter: () => {},
	setHeader: () => {},
	setTitle: (title) => notify("ui.setTitle", { title }),
	custom: async () => {
		notify("ui.notify", { message: "This extension needs a custom TUI component, which cpi does not support", type: "warning" });
		return undefined;
	},
	pasteToEditor: (text) => notify("ui.pasteToEditor", { text }),
	setEditorText: (text) => notify("ui.setEditorText", { text }),
	getEditorText: () => state.editorText ?? "",
	setEditorComponent: () => {},
	addAutocompleteProvider: () => {},
	getAllThemes: () => [],
	getTheme: () => undefined,
	setTheme: () => ({ success: false, error: "themes are not supported through the cpi bridge" }),
	getToolsExpanded: () => false,
	setToolsExpanded: () => {},
	get theme() {
		return undefined;
	},
};

function toolInfo(t) {
	const d = t.definition;
	return {
		name: d.name,
		label: d.label,
		description: d.description,
		parameters: JSON.parse(JSON.stringify(d.parameters ?? { type: "object", properties: {} })),
		promptSnippet: d.promptSnippet,
		promptGuidelines: d.promptGuidelines,
		exposure: d.exposure,
		defaultActive: d.defaultActive,
	};
}

const EVENTS = ["session_start", "session_shutdown", "session_compact", "session_tree", "agent_start", "agent_end", "turn_start",
	"turn_end", "message_start", "message_end", "tool_execution_start", "tool_execution_end", "model_select", "before_agent_start",
	"input", "tool_call", "tool_result", "context"];
function describe() {
	return {
		events: EVENTS.filter((e) => runner.hasHandlers(e)),
		tools: runner.getAllRegisteredTools().map(toolInfo),
		commands: runner.getRegisteredCommands().map((c) => ({ name: c.invocationName ?? c.name, description: c.description })),
	};
}

// ---------------------------------------------------------------- requests from C
handlers.init = async (m) => {
	const { cwd, agentDir, sessionFile, extensionPaths = [], noExtensions = false, trusted = false, mode = "interactive" } = m;
	process.chdir(cwd);
	const settingsManager = SettingsManager.create(cwd, agentDir);
	if (settingsManager.setProjectTrusted) settingsManager.setProjectTrusted(trusted);
	const loader = new DefaultResourceLoader({
		cwd,
		agentDir,
		settingsManager,
		packageCommandOutput: "ignore",
		additionalExtensionPaths: extensionPaths,
		noExtensions,
		// ponytail: codemode/tool-search need nested tool execution through C; not bridged yet
		disabledBuiltinExtensions: ["codemode", "tool-search", "llama.cpp"],
		noSkills: true,
		noPromptTemplates: true,
		noThemes: true,
		noContextFiles: true,
	});
	await loader.reload();
	const ext = loader.getExtensions();
	const modelRuntime = await ModelRuntime.create({ authPath: join(agentDir, "auth.json"), modelsPath: join(agentDir, "models.json") });
	runner = new ExtensionRunner(ext.extensions, ext.runtime, cwd, openSession(sessionFile, cwd), new ModelRegistry(modelRuntime));
	runner.onError((e) => notify("ui.notify", { message: `Extension error (${e.extensionPath}, ${e.event}): ${e.error}`, type: "error" }));
	runner.bindCore(
		{
			sendMessage: (message, options) => notify("sendMessage", { message, options }),
			sendUserMessage: (content, options) => notify("sendUserMessage", { content, options }),
			appendEntry: (customType, data) => notify("appendEntry", { customType, data }),
			setSessionName: (name) => notify("setSessionName", { name }),
			getSessionName: () => state.sessionName,
			setLabel: (entryId, label) => notify("setLabel", { entryId, label }),
			getActiveTools: () => state.activeTools ?? [],
			getAllTools: () => [...(state.builtinTools ?? []), ...runner.getAllRegisteredTools().map((t) => ({ name: t.definition.name, description: t.definition.description }))],
			getSettings: () => settingsManager.getSettings(),
			setActiveTools: (names) => {
				state.activeTools = names;
				notify("setActiveTools", { names });
			},
			refreshTools: () => notify("refreshTools", describe()),
			getCommands: () => describe().commands,
			setModel: async (model) => (await call("setModel", { provider: model.provider, id: model.id })) === true,
			getThinkingLevel: () => state.thinking,
			setThinkingLevel: (level) => {
				state.thinking = level;
				notify("setThinkingLevel", { level });
			},
		},
		{
			getModel: () => state.model,
			getScopedModels: () => [],
			isIdle: () => state.idle !== false,
			isProjectTrusted: () => trusted,
			getSignal: () => undefined,
			abort: () => notify("abort", {}),
			hasPendingMessages: () => false,
			shutdown: () => notify("shutdown", {}),
			getContextUsage: () => state.contextUsage,
			compact: (options) => notify("compact", { customInstructions: options?.customInstructions }),
			getSystemPrompt: () => state.systemPrompt ?? "",
		},
		{
			registerProvider: () => notify("ui.notify", { message: "Extension providers are not supported by cpi yet", type: "warning" }),
			registerNativeProvider: () => {},
			unregisterProvider: () => {},
			registerVirtualModel: () => {},
			unregisterVirtualModel: () => {},
		},
	);
	runner.setUIContext(ui, mode);
	return { ...describe(), errors: (ext.errors ?? []).map((e) => `${e.path}: ${e.error}`), paths: runner.getExtensionPaths() };
};

handlers.state = (m) => {
	Object.assign(state, m.state);
	if (m.sessionFile !== undefined && runner) runner.sessionManager = openSession(m.sessionFile, process.cwd());
};

handlers.emit = async (m) => (runner.hasHandlers(m.event.type) ? await runner.emit(m.event) : null);

handlers.before_agent_start = async (m) => {
	if (!runner.hasHandlers("before_agent_start")) return null;
	return await runner.emitBeforeAgentStart(m.trigger, m.options);
};

handlers.input = async (m) => (runner.hasHandlers("input") ? await runner.emitInput(m.text, m.images, m.source ?? "interactive") : { action: "continue" });

handlers.tool_call = async (m) => {
	if (!runner.hasHandlers("tool_call")) return { result: null, input: m.event.input };
	const event = m.event;
	const result = await runner.emitToolCall(event);
	return { result: result ?? null, input: event.input }; // handlers mutate event.input in place
};

handlers.tool_result = async (m) => (runner.hasHandlers("tool_result") ? ((await runner.emitToolResult(m.event)) ?? null) : null);

handlers.context = async (m) => (runner.hasHandlers("context") ? await runner.emitContext(m.messages) : m.messages);

handlers.tool_execute = async (m) => {
	const tool = runner.getToolDefinition(m.name);
	if (!tool) throw new Error(`Tool ${m.name} not found`);
	const ac = new AbortController();
	abortControllers.set(m.toolCallId, ac);
	try {
		const ctx = runner.createToolContext(m.toolCallId, ac.signal);
		const args = tool.prepareArguments ? tool.prepareArguments(m.args) : m.args;
		const r = await tool.execute(m.toolCallId, args, ac.signal, (partial) => notify("toolUpdate", { toolCallId: m.toolCallId, partial }), ctx);
		return { content: r?.content ?? [], details: r?.details, isError: r?.isError ?? false };
	} catch (e) {
		return { content: [{ type: "text", text: e?.message ?? String(e) }], isError: true };
	} finally {
		abortControllers.delete(m.toolCallId);
	}
};

handlers.tool_abort = (m) => abortControllers.get(m.toolCallId)?.abort();

handlers.command = async (m) => {
	const cmd = runner.getCommand(m.name);
	if (!cmd) throw new Error(`Unknown command /${m.name}`);
	await cmd.handler(m.args ?? "", runner.createCommandContext());
};

handlers.shutdown = async () => {
	if (runner?.hasHandlers("session_shutdown")) await runner.emit({ type: "session_shutdown", reason: "quit" });
	setTimeout(() => process.exit(0), 10);
};
