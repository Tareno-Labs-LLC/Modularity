"""Local Modularity companion for the official Codex Python SDK."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import secrets
from threading import Lock
import time
import webbrowser

from openai_codex import ApprovalMode, Codex, CodexConfig, Sandbox
from openai_codex.client import CodexClient
from openai_codex.generated.v2_all import GetAccountRateLimitsResponse, ReasoningEffort

# Static UI files served next to index.html (app code plus the vendored Phasewear UI kit).
STATIC_TYPES = {".js": "text/javascript; charset=utf-8", ".css": "text/css; charset=utf-8"}
PAGE_POLICY = ("default-src 'none'; connect-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
               "img-src 'self' data:; base-uri 'none'; form-action 'none'; frame-ancestors 'none'")
CATALOG_TTL_SECONDS = 300
TOOL_KINDS = {"commandExecution", "fileChange", "mcpToolCall", "dynamicToolCall", "webSearch"}
SHELL_WRAPPER = re.compile(r"""^(?:/usr)?(?:/bin/)?(?:ba|z)?sh\s+-l?c\s+(['"])(.*)\1$""", re.S)


def wire(model):
    return model.model_dump(mode="json", by_alias=True, exclude_none=True)


class Workspace:
    def __init__(self, project, edits, network, cli):
        self.project = project
        self.edits = edits
        self.network = network
        search_mode = "live" if network else "disabled"
        overrides = (
            f'sandbox_workspace_write.network_access={str(edits and network).lower()}',
            f'web_search="{search_mode}"',
        )
        environment = {key: value for key, value in os.environ.items()
                       if key not in {"OPENAI_API_KEY", "CODEX_API_KEY"}}
        self.config = CodexConfig(codex_bin=cli, cwd=str(project), env=environment,
                                  config_overrides=overrides, client_name="modularity_codex_plugin",
                                  client_title="Modularity Codex Plugin")
        self.codex = Codex(self.config)
        self.thread = None
        self.thread_overrides = {}
        self.turn = None
        self.login = None
        self.run_lock = Lock()
        self.catalog_lock = Lock()
        self.settings_lock = Lock()
        self.catalog_cache = None
        self.settings_path = project / "Library" / "CodexPlugin" / "settings.json"
        self.saved_choice = self.load_choice()

    def account(self):
        account = wire(self.codex.account()).get("account", {})
        kind = account.get("type", "")
        return {"signedIn": kind == "chatgpt", "plan": account.get("planType", ""),
                "project": self.project.name, "edits": self.edits, "network": self.network}

    def limits(self):
        client = CodexClient(self.config)
        try:
            client.start()
            client.initialize()
            result = client.request("account/rateLimits/read", None, response_model=GetAccountRateLimitsResponse)
            windows = wire(result).get("rateLimits", {})
            return {key: {field: value for field, value in windows[key].items()
                          if field in {"usedPercent", "windowDurationMins", "resetsAt"}}
                    for key in ("primary", "secondary") if windows.get(key)}
        finally:
            client.close()

    # ---- Model catalog and the persisted model / effort / Fast choice ----

    def catalog(self):
        with self.catalog_lock:
            if self.catalog_cache and time.monotonic() - self.catalog_cache[0] < CATALOG_TTL_SECONDS:
                return self.catalog_cache[1]
            models = []
            for model in wire(self.codex.models()).get("data", []):
                if model.get("hidden"):
                    continue
                tiers = model.get("serviceTiers") or []
                fast = next((tier for tier in tiers if str(tier.get("name", "")).lower() == "fast"),
                            tiers[0] if tiers else None)
                models.append({
                    "id": model["id"],
                    "model": model.get("model") or model["id"],
                    "name": model.get("displayName") or model["id"],
                    "description": model.get("description", ""),
                    "isDefault": bool(model.get("isDefault")),
                    "efforts": [{"id": option["reasoningEffort"], "description": option.get("description", "")}
                                for option in model.get("supportedReasoningEfforts", [])],
                    "defaultEffort": model.get("defaultReasoningEffort"),
                    "fast": {"id": fast["id"], "name": fast.get("name") or "Fast",
                             "description": fast.get("description", "")} if fast else None,
                    "upgrade": model.get("upgrade"),
                })
            self.catalog_cache = (time.monotonic(), models)
            return models

    @staticmethod
    def resolve(model_id, catalog):
        """Catalog entry for a choice; ``None`` selects the catalog's default model."""
        if model_id is not None:
            return next((entry for entry in catalog if entry["id"] == model_id), None)
        return next((entry for entry in catalog if entry["isDefault"]), catalog[0] if catalog else None)

    def normalize(self, choice, strict=True):
        """Validate a {model, effort, fast} choice against the live catalog.

        Strict mode rejects anything unavailable; lenient mode (used for the saved file,
        whose catalog may have changed since) drops the unavailable parts instead.
        """
        if not isinstance(choice, dict):
            if strict:
                raise ValueError("Send model settings as a JSON object.")
            choice = {}
        model_id, effort, fast = choice.get("model"), choice.get("effort"), choice.get("fast", False)
        if model_id is None and effort is None and not fast:
            return {"model": None, "effort": None, "fast": False}
        catalog = self.catalog()
        if model_id is not None and (not isinstance(model_id, str) or self.resolve(model_id, catalog) is None):
            if strict:
                raise ValueError("That model isn't available for this account.")
            model_id = None
        entry = self.resolve(model_id, catalog)
        if effort is not None and (not isinstance(effort, str) or entry is None
                                   or effort not in {option["id"] for option in entry["efforts"]}):
            if strict:
                raise ValueError("That reasoning effort isn't supported by the selected model.")
            effort = None
        if not isinstance(fast, bool):
            if strict:
                raise ValueError("Fast must be true or false.")
            fast = False
        return {"model": model_id, "effort": effort, "fast": bool(fast and entry and entry["fast"])}

    def load_choice(self):
        try:
            saved = json.loads(self.settings_path.read_text())
            return {key: saved.get(key) for key in ("model", "effort", "fast")} if isinstance(saved, dict) else {}
        except (OSError, ValueError):
            return {}

    def models(self):
        catalog = self.catalog()
        return {"models": catalog, "selection": self.normalize(self.saved_choice, strict=False)}

    def save_choice(self, choice):
        choice = self.normalize(choice)
        with self.settings_lock:
            self.settings_path.parent.mkdir(parents=True, exist_ok=True)
            temporary = self.settings_path.with_name(self.settings_path.name + ".tmp")
            temporary.write_text(json.dumps(choice, indent=2) + "\n")
            temporary.replace(self.settings_path)
            self.saved_choice = choice
        return choice

    def turn_options(self, choice):
        """Turn overrides for a validated choice.

        Codex keeps a turn's model/effort override for later turns of the same thread, so when
        the choice returns to "Default" after an override, the default is sent explicitly.
        """
        try:
            catalog = self.catalog()
        except Exception:
            if choice["model"] is None and choice["effort"] is None and not choice["fast"] and not self.thread_overrides:
                return {}  # Plain defaults still run when the catalog is briefly unavailable.
            raise
        entry = self.resolve(choice["model"], catalog)
        options = {}
        if choice["model"] is not None or "model" in self.thread_overrides:
            options["model"] = entry["model"] if entry else None
        if choice["effort"] is not None or "effort" in self.thread_overrides:
            effort = choice["effort"] or (entry and entry["defaultEffort"])
            options["effort"] = ReasoningEffort(effort) if effort else None
        if entry and entry["fast"]:
            # Explicit either way, so a service_tier default in the user's Codex config can't
            # run turns on Fast while the UI shows it off.
            options["turn_service_tier"] = entry["fast"]["id"] if choice["fast"] else "default"
        return {key: value for key, value in options.items() if value is not None}

    # ---- Turn streaming ----

    def relative(self, path):
        try:
            return Path(path).relative_to(self.project).as_posix()
        except ValueError:
            return path

    def describe(self, item):
        """Short (action, detail) summary of a tool item for the activity rows."""
        kind = item.get("type")
        if kind == "commandExecution":
            actions = item.get("commandActions") or []
            if actions and all(action.get("type") == "read" for action in actions):
                return "read", ", ".join(action.get("name") or self.relative(action.get("path", "")) for action in actions)
            if len(actions) == 1 and actions[0].get("type") == "listFiles":
                return "list", self.relative(actions[0].get("path") or ".")
            if len(actions) == 1 and actions[0].get("type") == "search":
                action = actions[0]
                where = f" in {self.relative(action['path'])}" if action.get("path") else ""
                return "search", (action.get("query") or action.get("command", "")) + where
            command = item.get("command", "")
            wrapped = SHELL_WRAPPER.match(command)
            return "run", wrapped.group(2) if wrapped else command
        if kind == "fileChange":
            return "edit", ", ".join(self.relative(change.get("path", "")) for change in item.get("changes") or [])
        if kind == "webSearch":
            action = item.get("action") or {}
            if action.get("type") == "openPage":
                return "open", action.get("url") or item.get("query", "")
            if action.get("type") == "findInPage":
                return "find", f"{action.get('pattern', '')} in {action.get('url', '')}".strip()
            return "web", item.get("query") or ", ".join(action.get("queries") or [])
        if kind == "mcpToolCall":
            return "tool", f"{item.get('server', '')} · {item.get('tool', '')}"
        return "tool", item.get("tool", "")

    def stream(self, prompt, choice, emit):
        if not self.account()["signedIn"]:
            raise ValueError("Sign in with ChatGPT before sending a prompt.")
        if self.thread is None:
            self.thread = self.codex.thread_start(
                cwd=str(self.project), sandbox=Sandbox.workspace_write if self.edits else Sandbox.read_only,
                approval_mode=ApprovalMode.deny_all,
                developer_instructions="You are assisting with a Modularity game project. "
                "Use its saved project files as context. Follow the workspace permissions for this task.",
            )
            self.thread_overrides = {}
        options = self.turn_options(choice)
        self.turn = self.thread.turn(prompt, **options)
        self.thread_overrides.update({key: value for key, value in options.items() if key in {"model", "effort"}})
        streamed_messages = set()
        try:
            for event in self.turn.stream():
                if event.method == "item/agentMessage/delta":
                    if event.payload.item_id not in streamed_messages:
                        if streamed_messages:
                            emit("text", "\n\n")
                        streamed_messages.add(event.payload.item_id)
                    emit("text", event.payload.delta)
                elif event.method in {"item/started", "item/completed"}:
                    item = wire(event.payload)["item"]
                    kind = item.get("type")
                    if kind in TOOL_KINDS:
                        action, detail = self.describe(item)
                        status = item.get("status") or ("completed" if event.method == "item/completed" else "inProgress")
                        tool = {"id": item["id"], "kind": kind, "name": item.get("tool", ""), "status": status,
                                "action": action, "detail": detail[:600]}
                        if item.get("exitCode") is not None:
                            tool["exitCode"] = item["exitCode"]
                        emit("tool", tool)
                    if (event.method == "item/completed" and kind == "agentMessage"
                            and item["id"] not in streamed_messages and item.get("text")):
                        emit("text", ("\n\n" if streamed_messages else "") + item["text"])
                        streamed_messages.add(item["id"])
                elif event.method == "thread/tokenUsage/updated":
                    emit("usage", wire(event.payload).get("tokenUsage", {}).get("last", {}))
                elif event.method == "turn/completed":
                    result = wire(event.payload)["turn"]
                    if result.get("error"):
                        emit("error", result["error"].get("message", "Codex turn failed."))
                    emit("done", result.get("status", "completed"))
        except (BrokenPipeError, ConnectionResetError):
            self.turn.interrupt()
            raise
        finally:
            self.turn = None


def handler_for(workspace, token):
    root = Path(__file__).resolve().parent
    page = (root / "index.html").read_bytes()
    assets = {"/" + path.relative_to(root).as_posix(): (STATIC_TYPES[path.suffix], path.read_bytes())
              for path in root.rglob("*") if path.suffix in STATIC_TYPES and path.is_file()}

    class Handler(BaseHTTPRequestHandler):
        def reply(self, status, payload):
            body = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def local_host(self):
            return self.headers.get("Host") == f"127.0.0.1:{self.server.server_port}"

        def trusted(self):
            host = f"127.0.0.1:{self.server.server_port}"
            return (self.local_host() and
                    self.headers.get("Origin", f"http://{host}") == f"http://{host}" and
                    secrets.compare_digest(self.headers.get("X-Modularity-Session", "").encode(), token.encode()))

        def static(self, content_type, body, extra=()):
            self.send_response(200)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("Cache-Control", "no-store")
            for name, value in extra:
                self.send_header(name, value)
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path == "/" and self.local_host():
                self.static("text/html; charset=utf-8", page,
                            (("Referrer-Policy", "no-referrer"), ("Content-Security-Policy", PAGE_POLICY)))
            elif self.path in assets and self.local_host():
                self.static(*assets[self.path])
            elif not self.trusted():
                self.reply(403, {"error": "Open the session URL printed by the plugin."})
            elif self.path == "/account":
                self.action(workspace.account)
            elif self.path == "/limits":
                self.action(workspace.limits)
            elif self.path == "/models":
                self.action(workspace.models)
            else:
                self.reply(404, {"error": "Unknown endpoint."})

        def action(self, callback):
            try:
                self.reply(200, callback())
            except (BrokenPipeError, ConnectionResetError):
                return
            except ValueError as error:
                self.reply(400, {"error": str(error)})
            except Exception as error:
                self.reply(502, {"error": str(error)})

        def body(self, limit):
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= limit:
                raise ValueError()
            return json.loads(self.rfile.read(length))

        def do_POST(self):
            if not self.trusted():
                self.reply(403, {"error": "Invalid local session."})
                return
            if self.path == "/stop":
                turn = workspace.turn
                self.action(lambda: {"stopped": bool(turn is not None and turn.interrupt() is not None)})
                return
            if self.path == "/settings":
                try:
                    choice = self.body(4096)
                except (ValueError, TypeError):
                    self.reply(400, {"error": "Send model settings as a JSON object."})
                    return
                self.action(lambda: workspace.save_choice(choice))
                return
            if self.path not in {"/run", "/login", "/new"}:
                self.reply(404, {"error": "Unknown endpoint."})
                return
            if not workspace.run_lock.acquire(blocking=False):
                self.reply(409, {"error": "A Codex turn is already running."})
                return
            try:
                if self.path == "/new":
                    workspace.thread = None
                    workspace.thread_overrides = {}
                    self.reply(200, {})
                elif self.path == "/login":
                    def login():
                        workspace.login = workspace.codex.login_chatgpt()
                        return {"url": workspace.login.auth_url}
                    self.action(login)
                else:
                    self.run_prompt()
            finally:
                workspace.run_lock.release()

        def run_prompt(self):
            try:
                request = self.body(131072)
                prompt = request["prompt"]
                if not isinstance(prompt, str) or not prompt.strip():
                    raise ValueError()
            except (ValueError, KeyError, TypeError):
                self.reply(400, {"error": "Enter a non-empty prompt under 128 KiB."})
                return
            try:
                choice = workspace.normalize({key: request.get(key) for key in ("model", "effort", "fast")
                                              if key in request})
            except ValueError as error:
                self.reply(400, {"error": str(error)})
                return
            except Exception as error:
                self.reply(502, {"error": f"Couldn't load the model list: {error}"})
                return

            self.send_response(200)
            self.send_header("Content-Type", "application/x-ndjson")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()

            def emit(kind, value):
                self.wfile.write((json.dumps({"kind": kind, "value": value}) + "\n").encode())
                self.wfile.flush()

            try:
                workspace.stream(prompt, choice, emit)
            except (BrokenPipeError, ConnectionResetError):
                return
            except Exception as error:
                emit("error", str(error))

    return Handler


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project", type=Path, default=Path.cwd(), help="Project directory or .modu descriptor")
    parser.add_argument("--allow-edits", action="store_true", help="Allow Codex to edit project files")
    parser.add_argument("--network", action="store_true", help="Enable live search and, with edits enabled, shell networking")
    parser.add_argument("--codex-bin", help="Use a particular compatible Codex executable")
    parser.add_argument("--no-browser", action="store_true", help="Print the local URL only")
    args = parser.parse_args()
    path = args.project.resolve()
    if path.is_dir():
        path = path / "project.modu"
    if not path.is_file() or path.suffix.lower() != ".modu":
        parser.error("Specify a Modularity project directory or its .modu descriptor.")
    workspace = Workspace(path.parent, args.allow_edits, args.network, args.codex_bin)
    try:
        token = secrets.token_urlsafe(32)
        with ThreadingHTTPServer(("127.0.0.1", 0), handler_for(workspace, token)) as server:
            url = f"http://127.0.0.1:{server.server_port}/#{token}"
            print(url, flush=True)
            if not args.no_browser:
                webbrowser.open(url)
            server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        workspace.codex.close()


if __name__ == "__main__":
    main()
