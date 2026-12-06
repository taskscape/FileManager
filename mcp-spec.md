# MCP Server — Implementation Specification

Expose File Manager's file and FTP operations to Model Context Protocol (MCP) clients, so an external agent can browse and operate on local and network disks and transfer files to and from the FTP hosts already saved in the application — reusing the host's own path model, operation behaviour, and stored credentials, without the agent ever handling a password.

| Item | Value |
| --- | --- |
| Document | `mcp-spec.md` |
| Status | Ready for implementation (v1) |
| Date | 2026-12-04 |
| Baseline | `main` at `1967ca30` (File Manager 6.0 line) |
| Deliverable | New menu-extension plug-in `mcpsrv.spl` (display name **MCP Server**), a versioned FTP automation interface exported from the existing `ftp.spl`, their language modules, help, tests, CI and documentation updates |
| SDK impact | None to the published SDK ABI. Uses the existing plug-in SDK (`LAST_VERSION_OF_SALAMANDER`). The bridge↔FTP contract is a private, versioned, in-process interface between two first-party plug-ins, not an SDK change |
| Supported OS | The installer floor, Windows 10 1809 (`Installer/setup.iss`, `MinVersion=10.0.17763`) and later; Win32 and x64 builds |
| Transport | MCP Streamable HTTP over a WinSock loopback listener bound to `127.0.0.1`, plus an optional stdio proxy for stdio-only clients. No `http.sys` URL reservation, no administrator rights (AGENTS.md runner constraint) |

## Contents

- [How to use this document](#how-to-use-this-document)
- [Decision record](#decision-record)
- [Part A — Feature overview and user guide](#part-a--feature-overview-and-user-guide)
- [Part B — Implementation task list](#part-b--implementation-task-list)
- [Part C — Normative reference](#part-c--normative-reference)

## How to use this document

- **Part A** explains the feature and how it is used. Read it first; it defines the observable behaviour.
- **Part B** is the implementation task list. Every `- [ ]` item is a unit of work that an implementer checks off when its acceptance criteria are met. Phases are ordered by dependency; tasks within a phase may run in parallel unless a dependency is stated.
- **Part C** is the normative reference — protocol surface, tool catalogue, path and operation semantics, interfaces, security model, and file inventories. Tasks cite it as `→ C.x.y`.
- The keywords MUST, MUST NOT, SHOULD, and MAY follow RFC 2119.
- Repository rules from `AGENTS.md` apply to every task and are not repeated per task:
  - every source change carries a concise nearby comment documenting its intent, invariant, or compatibility constraint;
  - `scripts/runtests.ps1` and the GitHub Actions pipelines stay in parity (toolchain, prerequisites, filters, ordering, skip policy);
  - completion requires a full `scripts/runtests.ps1` run under pipeline conditions, reported with its invocation and result;
  - builds use the Visual Studio 2026 developer environment (MSVC `v145`).
- When an implementation deviates from this document, update the document in the same change and record the reason in [C.13](#c13-risks-and-open-items).

## Decision record

| ID | Decision | Rationale |
| --- | --- | --- |
| D-01 | Implement the server as an in-process **menu-extension plug-in** `mcpsrv` (`src/plugins/mcpsrv`), not a core feature and not an external process that drives the app. | The SDK already exposes everything the server must call (panel paths, path change to disk and to plug-in file systems, core copy/move/delete commands, selection, refresh notifications, configuration persistence, language modules, worker threads). The feature stays optional, isolated, unloadable, and needs no ABI change. Feasibility evidence: [C.1](#c1-feasibility-and-architecture). |
| D-02 | The MCP transport is **Streamable HTTP on a WinSock loopback listener** bound to `127.0.0.1` (ephemeral or configured port), implemented in-process. An optional tiny **stdio proxy executable** `mcpsrv-stdio.exe` forwards stdio JSON-RPC to the loopback endpoint for clients that only launch stdio servers. | Streamable HTTP is MCP's interoperable transport for a long-lived server and lets an already-running GUI accept connections by URL. A hand-written HTTP/1.1 + SSE server on WinSock avoids an `http.sys` URL reservation (which needs admin) and reuses the socket patterns already present in `src/plugins/ftp/sockets.cpp`. The stdio proxy keeps stdio-only clients working without duplicating the protocol. |
| D-03 | **Disk and network (UNC) operations are implemented inside the bridge** with Win32 long-path (`\\?\`) calls (`CopyFileExW`, `MoveFileWithProgressW`, recursive enumeration and delete), not by posting the core copy command. | The SDK gives plug-ins no callable copy engine (`CSalamanderForOperationsAbstract` exposes only progress and `MoveFiles`, `spl_com.h:848`). The core F5/F6 engine is interactive (target prompt, overwrite confirmation) and cannot run silently from the public SDK. A self-implemented, deterministic, cancellable copy — the same choice the Delivery Handoff plug-in made (`handoff-spec.md` C.1.1) — gives silent, testable local/network operations. |
| D-04 | **FTP operations go through the FTP plug-in**, which is extended with a private, versioned **FTP automation interface** exported from `ftp.spl` (`GetFTPAutomationInterface`). The bridge resolves it in-process via `GetModuleHandle("ftp.spl")` + `GetProcAddress`. | The FTP client, its worker/queue engine (`operats*.cpp`), path parsing, TLS, and the saved-bookmark list with encrypted passwords all already live in the FTP plug-in (`src/plugins/ftp`). Reimplementing any of it is wasteful and unsafe. Saved hosts are **private** to the FTP plug-in's configuration and have no SDK accessor, so a first-party interface is the only correct way to enumerate and use them. |
| D-05 | **Saved FTP hosts are addressed by stable bookmark handle or name; credentials never cross the MCP boundary.** The FTP plug-in decrypts stored passwords in-process only (`CFTPServer::EnsurePasswordCanBeDecrypted`, `ftp.h`). Enumeration returns name, host, port, user, and protocol — never the password. | The user's requirement is "operate against the hosts saved in the application." The agent selects a host; the plug-in supplies the secret internally. This matches the product's privacy posture and keeps the server safe to expose to an LLM. |
| D-06 | The server is **off by default** and **loopback-only**. Starting it requires an explicit user action (menu command or a configuration opt-in) and the connecting client MUST present a **session token** minted by the plug-in and shown to the user. | A port that performs credentialed file and FTP operations on request is high-risk. Opt-in, loopback binding, and a per-run token make exposure deliberate and auditable. |
| D-07 | Destructive and outward operations default to **guarded** behaviour: delete and overwrite require an explicit non-default flag per call; writes are confined to a configurable **root allowlist**; every operation is written to an **audit log**. | Defence in depth for an agent-driven surface. The FTP plug-in's existing logging is reused for FTP calls. |
| D-08 | Every long operation runs on a **plug-in-owned worker thread**; every SDK call is **marshalled to the main thread**; the host message loop is never blocked. | The plug-in SDK and the host are main-thread/message-loop bound and not thread-safe. This is the same threading discipline recorded in `handoff-spec.md` D-12 and `architecture.md`. |
| D-09 | The protocol layer (JSON-RPC 2.0, MCP handshake, tool schemas) is **implemented natively with no third-party dependency**, reusing the repository's bounded JSON facilities. | Consistent with the project's native, dependency-light, deterministically testable engine style (`handoff-spec.md` D-11). An external managed-language adapter was considered and deferred ([C.1.2](#c12-alternatives-considered)). |

---

# Part A — Feature overview and user guide

## A.1 Summary

File Manager already treats local disks, network shares, and FTP/FTPS servers as one thing: paths. Local and UNC paths are Windows file-system paths; FTP is a plug-in file system addressed as `ftp:` / `ftps:` paths (`src/plugins/ftp/ftp.cpp:359-367`). Copying from an FTP path to a disk path is a download; the reverse is an upload — one model, one set of verbs.

**MCP Server** exposes that model to Model Context Protocol clients. When the user turns the server on, File Manager listens on a loopback address and advertises a small set of MCP **tools**: list a directory, read file metadata, copy, move, delete, make a directory (on local, UNC, or FTP paths), plus FTP-specific tools to list the saved hosts and open or transfer against one by name. An MCP client such as an AI assistant connects, discovers the tools, and performs file work through the running application — using the application's own path handling and, for FTP, the application's saved connections and stored credentials.

The motivating request:

> "Download the latest build from my 'Production' FTP bookmark into `D:\incoming`, then copy the signed installers to `\\fileserver\releases`."

| Part of the request | MCP tool | What the server does |
| --- | --- | --- |
| "my 'Production' FTP bookmark" | `ftp_list_bookmarks`, then address by handle | FTP plug-in resolves the saved bookmark; uses its stored, decrypted credential in-process |
| "download … into `D:\incoming`" | `fs_copy` from an `ftp:` source to a disk target | FTP plug-in's engine performs the transfer; bytes land on disk |
| "copy the signed installers to `\\fileserver\releases`" | `fs_copy` disk → UNC | bridge copies with Win32 long-path calls, verified |

## A.2 Users and scenarios

| User | Scenario | What MCP makes possible |
| --- | --- | --- |
| Developer with an AI coding assistant | Stage build artefacts across local, share, and FTP | One agent drives the file manager it already trusts, instead of separate shell and FTP tooling |
| Power user automating routine transfers | "Pull today's logs from each saved FTP host into a dated folder" | The agent enumerates saved hosts and transfers without being told hostnames or passwords |
| Operations / release engineer | Reproducible publish to a share and an FTP drop | The same saved connections used interactively are used by automation, with an audit trail |

## A.3 Goals and non-goals

Goals:

- **G1** Let an MCP client list directories and read item metadata on local, UNC, and FTP/FTPS paths through the running application.
- **G2** Let an MCP client copy, move, delete, and create directories across those path kinds, including disk↔FTP transfers (download/upload).
- **G3** Let an MCP client enumerate the FTP hosts saved in the application and operate against one by stable handle or name, reusing the application's stored credentials.
- **G4** Never expose stored passwords to the client or over the wire.
- **G5** Run off by default, loopback-only, token-gated, with a root allowlist, guarded destructive operations, and an audit log.
- **G6** Report progress and partial results for long operations; support cancellation.
- **G7** Keep the host responsive: no operation blocks the UI; the server can be stopped at any time and on plug-in unload/shutdown.

Non-goals for v1 (candidates for later versions in [C.13](#c13-risks-and-open-items)):

- Adding, editing, or deleting saved FTP bookmarks, proxy servers, or server types through MCP (v1 is read-and-use only for the bookmark list).
- Driving non-FTP plug-in file systems (archives, registry, network neighbourhood, portable devices) as MCP sources or targets.
- Viewing/editing file **contents** through MCP beyond metadata and byte-accurate copy; no text diff, no in-place edit.
- Remote (non-loopback) exposure, multi-user auth, or OAuth.
- Changing application configuration, panel layout, or invoking arbitrary core commands via MCP.
- A packaged managed-language MCP adapter (the native server is primary; see [C.1.2](#c12-alternatives-considered)).

## A.4 Glossary

| Term | Meaning |
| --- | --- |
| Bridge | The `mcpsrv` plug-in: hosts the listener, the protocol, main-thread marshalling, and disk/UNC operations. |
| FTP automation interface | The private, versioned C++ interface exported by `ftp.spl` that the bridge calls for bookmark enumeration and non-interactive FTP operations ([C.4](#c4-ftp-automation-interface)). |
| Path kind | `disk` (a Windows path, local or UNC), or `ftp` (an `ftp:`/`ftps:` plug-in file-system path). |
| Bookmark | A saved FTP server (`CFTPServer`) in the FTP plug-in's `CFTPServerList`, with an encrypted password (`src/plugins/ftp/ftp.h:497,618`). |
| Bookmark handle | A stable, opaque identifier the FTP automation interface assigns to a bookmark for the lifetime of a server session ([C.4.2](#c42-bookmark-enumeration)). |
| Tool | An MCP tool: a named operation with a JSON input schema the client can discover and call ([C.3.3](#c33-tool-catalogue)). |
| Session token | A random secret minted when the server starts; a client MUST present it to call tools ([C.6.2](#c62-authentication-and-binding)). |
| Root allowlist | The set of disk roots within which writes are permitted ([C.6.3](#c63-path-confinement-and-guards)). |
| Audit log | The append-only record of every tool call and its outcome ([C.6.4](#c64-audit-log)). |

## A.5 User guide

### A.5.1 Turning the server on

1. **Plugins → MCP Server → Start Server** (or enable *Start automatically* in configuration). The command is enabled whenever the plug-in is loaded.
2. The plug-in binds a loopback listener and shows a small, non-modal **Server status** window: the endpoint URL (`http://127.0.0.1:<port>/mcp`), the session token (copyable, maskable), connection count, and a live tail of the audit log.
3. The user configures their MCP client with that URL and token. For a stdio-only client, the user points it at `mcpsrv-stdio.exe --endpoint http://127.0.0.1:<port>/mcp --token <token>`.

### A.5.2 Commands

| Command | Effect |
| --- | --- |
| **Start Server** / **Stop Server** | Bind / unbind the loopback listener; stopping aborts in-flight operations cooperatively. |
| **Server Status…** | Show the status window (endpoint, token, connections, audit tail). |
| **Copy Token** | Copy the current session token to the clipboard. |
| **Configuration…** | Port selection (auto or fixed), auto-start, root allowlist, guard defaults, audit-log location and rotation. |

### A.5.3 What a client can do

Once connected and authenticated, a client discovers the tools in [C.3.3](#c33-tool-catalogue): `fs_list`, `fs_stat`, `fs_copy`, `fs_move`, `fs_delete`, `fs_mkdir`, `ftp_list_bookmarks`, `ftp_open`, `ftp_list`, and the transfer tools. Paths are strings: `C:\…`, `\\server\share\…`, or `ftp://user@host:port/path`. FTP bookmark tools take a bookmark handle so the client never needs a hostname or a password.

### A.5.4 Safety the user sees

- The server is **off until started**, and **only listens on `127.0.0.1`**.
- Delete and overwrite fail unless the client set the explicit flag for that call; the status window surfaces each such attempt.
- Writes outside the configured root allowlist are refused.
- Stored FTP passwords are never shown to the client or written to the audit log.
- Stopping the server, unloading the plug-in, or closing the application aborts everything cleanly.

### A.5.5 Troubleshooting

| Symptom | Cause / action |
| --- | --- |
| Client cannot connect | Server not started, wrong port, or missing/incorrect token; check the status window. |
| FTP tool returns *bookmark requires interactive input* | The saved bookmark has no stored password (`SavePassword` is off) or needs a one-time prompt; open it once interactively, or enable password saving for that bookmark. |
| Write refused | Target is outside the root allowlist, or a destructive flag was not set. |
| Transfer stalls | FTP server/network; the FTP plug-in's log (reused) holds the protocol trace. |

---

# Part B — Implementation task list

Check each box when its acceptance criteria are met. Task IDs are stable; cite them in commits and pull requests.

## Phase 0 — Foundations and spikes

- [ ] **T0.1 Scaffold the plug-in** (→ [C.2](#c2-change-inventory-and-source-layout), [C.5](#c5-plug-in-host-integration))
  - [ ] Create `src/plugins/mcpsrv/` from the minimal menu-extension pattern in `src/plugins/demomenu/` and the entry/connect/config pattern in `src/plugins/checksum/checksum.cpp`.
  - [ ] Add `vcxproj/mcpsrv.vcxproj` (+ `.filters`, `mcpsrv.props`) for `Debug|Win32`, `Debug|x64`, `Release|Win32`, `Release|x64`, importing `x86.props`/`x64.props`, `plugin_base.props`, `plugin_debug.props`/`plugin_release.props` exactly as the FTP and checksum plug-in projects do; set `<LanguageStandard>stdcpplatest</LanguageStandard>` and add `..\..\..` to `AdditionalIncludeDirectories`.
  - [ ] Add `vcxproj/lang_mcpsrv.vcxproj` + `lang_mcpsrv.props` and `vcxproj/lang_pl_mcpsrv.vcxproj`; outputs `plugins\mcpsrv\lang\english.slg` and `polish.slg`.
  - [ ] `mcpsrv.def` exports `SalamanderPluginEntry` and `SalamanderPluginGetReqVer`.
  - [ ] `versinfo.rh2`: version `1.0.0`, description "MCP Server plugin for File Manager", copyright as other first-party plug-ins.
  - [ ] Add the three projects to `src/vcxproj/salamand.sln` with all four configurations mapped.
  - [ ] Allocate unused Debug base addresses in `src/plugins/shared/baseaddr_x64.txt` / `baseaddr_x86.txt`; confirm with `dumpbin /headers` that the Debug `mcpsrv.spl` does not overlap the next module.
  - Acceptance: the solution builds `Debug|Win32`, `Debug|x64`, `Release|x64` with no warnings (PR builds treat warnings as errors); the plug-in auto-installs from a fresh profile, appears in Plugins Manager, shows **About**, and unloads cleanly.

- [ ] **T0.2 Protocol/engine boundary** (→ [C.2.2](#c22-source-layout), [C.2.3](#c23-engine-interfaces))
  - [ ] Create `src/plugins/mcpsrv/engine/` for host-independent code (JSON-RPC framing, MCP message model, tool schema model, path classification, request validation). Engine files MUST NOT include `precomp.h`, SDK headers (`spl_*.h`), `dbg.h`, or WinLib; only Windows SDK and C++ standard library. Mark engine `.cpp` `PrecompiledHeader=NotUsing`. Engine code MUST NOT depend on `char` signedness (plug-ins compile with `/J`).
  - [ ] Define the host seams `IMcpTransport`, `IMcpDispatcher`, `IFileOps`, `IFtpOps`, `IMcpAudit`, `IMcpProgress` (→ [C.2.3](#c23-engine-interfaces)) so the protocol engine is testable with doubles and no live sockets, host, or FTP plug-in.
  - Acceptance: a native console test links the engine with only `/I src/plugins/mcpsrv/engine /I src` and drives a full `initialize` → `tools/list` → `tools/call` exchange against in-memory doubles.

- [ ] **T0.3 Spike: loopback HTTP + SSE listener** (→ [C.6.1](#c61-transport), reuse `src/plugins/ftp/sockets.cpp`)
  - [ ] Stand up a WinSock loopback listener on `127.0.0.1:0` (ephemeral), accept one HTTP/1.1 `POST /mcp` with a JSON body, return a JSON response, and hold an SSE stream (`text/event-stream`) for server→client messages. Bind strictly to `127.0.0.1` (and optionally `[::1]`); reject any non-loopback peer.
  - [ ] Confirm no `http.sys` URL reservation and no administrator rights are required (AGENTS.md runner constraint).
  - Acceptance: a test client completes the MCP initialize handshake over the spike listener on Win32 and x64, Debug and Release; the listener refuses a connection from a non-loopback address.

- [ ] **T0.4 Spike: FTP automation interface resolution** (→ [C.4](#c4-ftp-automation-interface))
  - [ ] Add a minimal `GetFTPAutomationInterface` export to `ftp.spl` returning a versioned interface whose only v0 method reports the interface version; resolve it from a throwaway caller via `GetModuleHandle`/`GetProcAddress` while both plug-ins are loaded.
  - [ ] Confirm the resolution works regardless of plug-in load order, and that a bridge built against a newer interface version degrades gracefully against an older `ftp.spl` (version negotiation, [C.4.1](#c41-interface-identity-and-versioning)).
  - Acceptance: the caller obtains the interface and its version; absence of `ftp.spl` yields a clean "FTP unavailable" state, not a crash.

- [ ] **T0.5 Ratchet dry run**: run the repository's native-safety ratchets (`tools/verify-no-new-raw-thread-creation.ps1`, `verify-no-new-terminatethread.ps1`, `verify-no-new-gettickcount.ps1`, `verify-no-new-max-path-buffers.ps1`, `verify-no-new-unsafe-string-calls.ps1`) with `-BaseCommit origin/main`, and `tools/test-unsafe-api-baseline.ps1`, on the scaffold. Acceptance: all pass without baseline regeneration or exemptions.

## Phase 1 — Protocol engine

- [ ] **T1.1 JSON-RPC 2.0 framing** `engine/jsonrpc.{h,cpp}` (→ [C.3.1](#c31-jsonrpc-and-framing)): request/response/notification/error objects; batch rejected per MCP; bounded parse reusing the repository's bounded JSON reader; every error maps to a JSON-RPC error object with a stable code. Acceptance: table-driven tests including malformed, oversized, and partial frames; never crashes, hangs, or over-allocates.
- [ ] **T1.2 MCP lifecycle** `engine/mcp_session.{h,cpp}` (→ [C.3.2](#c32-lifecycle-and-capabilities)): `initialize`/`initialized`, protocol-version negotiation, `capabilities` advertising `tools` (list + `listChanged: false` for v1), `ping`, graceful `shutdown`. Acceptance: conformance tests for the handshake and version mismatch.
- [ ] **T1.3 Tool registry and schemas** `engine/tools.{h,cpp}` (→ [C.3.3](#c33-tool-catalogue)): `tools/list` returns the catalogue with JSON Schemas; `tools/call` validates arguments against the schema before dispatch; unknown tool and schema-invalid arguments return the documented errors. Acceptance: each tool has at least one valid and one schema-invalid case.
- [ ] **T1.4 Request validation and path classification** `engine/path_kind.{h,cpp}` (→ [C.3.4](#c34-path-model), [C.6.3](#c63-path-confinement-and-guards)): classify a path string as `disk` (local/UNC) or `ftp`/`ftps`; normalize; reject ambiguous, relative, device, and stream-qualified forms; apply the root allowlist and guard flags. Acceptance: tests for each path kind, confinement escapes (`..`, `\\?\`, UNC, 8.3, symlink/junction targets), and guard enforcement.

## Phase 2 — Disk and network operations (in-bridge)

- [ ] **T2.1 Disk file ops** `fileops_win.{h,cpp}` implementing `IFileOps` (→ [C.3.3](#c33-tool-catalogue), D-03): enumerate (`fs_list`), stat (`fs_stat`), copy (`CopyFileExW` with progress + verification), move (`MoveFileWithProgressW`, cross-volume = copy+delete), delete (guarded; recursive with cooperative cancellation), mkdir. All on `\\?\` long paths; never traverse directory reparse points during recursive delete without the explicit flag. Acceptance: tests for large trees, long paths, cross-volume move, cancellation, and guard enforcement.
- [ ] **T2.2 Progress and cancellation** (→ [C.5.3](#c53-threading-and-lifetime)): operations report progress through `IMcpProgress`; the client receives progress notifications or can poll; a client `cancel` and a server stop both abort cooperatively. Acceptance: a cancelled copy leaves no partial target under the final name.

## Phase 3 — FTP automation interface and FTP operations

- [ ] **T3.1 Define and export the FTP automation interface** in `ftp.spl` (→ [C.4](#c4-ftp-automation-interface)): `GetFTPAutomationInterface` returning `IFTPAutomation` with bookmark enumeration ([C.4.2](#c42-bookmark-enumeration)) and non-interactive operations ([C.4.3](#c43-non-interactive-operations)). Enumeration returns name/host/port/user/protocol/flags — **never** the password. Operations reuse the existing engine in `operats*.cpp`, path parsing, TLS, and `CFTPServer::EnsurePasswordCanBeDecrypted` for stored credentials; they run on the FTP plug-in's own worker threads and accept a cooperative stop and a progress sink.
  - Acceptance: an FTP-plug-in native test lists bookmarks and performs list/download/upload/delete/mkdir against a loopback FTP fixture using a saved bookmark; no password is returned by any method.
- [ ] **T3.2 Bridge FTP adapter** `ftpops_bridge.{h,cpp}` implementing `IFtpOps` by calling `IFTPAutomation` (→ [C.4](#c4-ftp-automation-interface)): resolve the interface (T0.4), map `ftp_*` tools and `ftp:`-path `fs_*` operations onto it, translate errors, and surface "interactive input required" when a bookmark cannot proceed headlessly (no stored password). Acceptance: tool-level tests against the FTP interface double and the loopback FTP fixture.
- [ ] **T3.3 Cross-kind transfer** (→ [C.3.4](#c34-path-model)): `fs_copy`/`fs_move` with one disk endpoint and one `ftp:` endpoint dispatch to the FTP interface's download/upload; disk↔disk uses T2.1; ftp↔ftp (same or different bookmark) uses the FTP interface (server-side where supported, else via a bounded temp staging file with audit). Acceptance: download, upload, and ftp→ftp cases verified against the fixture.

## Phase 4 — Host integration, security, and the server window

- [ ] **T4.1 Entry, menu, configuration** (→ [C.5.1](#c51-identity-entry-and-registration), [C.5.2](#c52-menu-commands), [C.7](#c7-configuration-persistence)): `FUNCTION_CONFIGURATION | FUNCTION_LOADSAVECONFIGURATION`; Start/Stop/Status/Copy-Token/Configuration commands; load/save port, auto-start, root allowlist, guard defaults, audit settings.
- [ ] **T4.2 Threading and marshalling** (→ [C.5.3](#c53-threading-and-lifetime), D-08): listener and workers on plug-in-owned threads via `CThreadQueue`; a main-thread marshaller (hidden window + custom message, or `PostMenuExtCommand(id, TRUE)`) for every SDK call (`GetPanelPath`, `ChangePanelPathToDisk`, `ChangePanelPathToPluginFS`, `PostChangeOnPathNotification`, `PostSalamanderCommand`); no SDK call off the main thread; no blocking of the host loop. The plug-in creates no threads except through `CThreadQueue`/`CPluginThreadOwner` and never calls `TerminateThread`.
- [ ] **T4.3 Security** (→ [C.6](#c6-security-privacy-and-reliability)): loopback-only bind; session token minting and check; root allowlist enforcement; guard flags for delete/overwrite; refusal of non-loopback peers; redaction of secrets in all outputs.
- [ ] **T4.4 Audit log** `audit.{h,cpp}` (→ [C.6.4](#c64-audit-log)): append-only, rotating, every tool call with caller, arguments (paths; bookmark handle, never password), outcome, byte counts; reuse the FTP plug-in's log for the FTP leg where natural.
- [ ] **T4.5 Server status window** (→ [C.8](#c8-user-interface)): modeless, plug-in-UI-thread window showing endpoint, token (maskable/copyable), connection count, and audit tail; Start/Stop; honours always-on-top; registered in a `CWindowQueue`; closes on Release.
- [ ] **T4.6 Release/shutdown** (→ [C.5.3](#c53-threading-and-lifetime)): `Release(parent, force)` stops the listener, aborts operations (`CThreadQueue::KillAll(force, …)`), joins workers, and shows no UI under `IsCriticalShutdown()`.

## Phase 5 — stdio proxy

- [ ] **T5.1 `mcpsrv-stdio.exe`** (→ D-02, [C.6.1](#c61-transport)): a tiny console executable that reads MCP JSON-RPC on stdin, forwards to the loopback endpoint with the token, and writes responses/SSE events to stdout; `--endpoint` and `--token` arguments; exits when stdin closes. Built as a separate project; staged by the installer next to `mcpsrv.spl`. Acceptance: a stdio-only client completes initialize and a `tools/call` through the proxy.

## Phase 6 — Content, localization, help, icon

- [ ] **T6.1** English and Polish language modules complete (menu text, status window, configuration, error strings), `/* do not translate! */` on the internal name.
- [ ] **T6.2** Help topics for every command and an overview of the tool catalogue and security model; `IDH_*` IDs wired; help compiled and merged (`help/src/compileall.bat`, `salamand.hhc`).
- [ ] **T6.3** Plug-in icon (`src/res/toolbars/PluginMcpsrv.svg` + sizes) and mapping in `src/svg.cpp` `GetPluginSVGName`; menu bitmap.

## Phase 7 — Tests, CI parity, packaging, documentation

- [ ] **T7.1 Native engine tests** `tests/McpEngineTests/**`: protocol conformance, tool schema validation, path classification/confinement, guard enforcement, JSON limits.
- [ ] **T7.2 FTP interface tests**: bookmark enumeration redaction and the operation set against a loopback FTP fixture (gated like other live-FTP tests under the `LiveFtp` category so they stay out of the blocking inventory, mirroring `scripts/runtests.ps1`'s default `NUnitFilter`).
- [ ] **T7.3 UI/integration tests** `tests/FileManager.UiTests/McpServerUiTests.cs`: start/stop, token gate (rejected without token), loopback-only refusal, a disk `fs_copy` and an FTP download end to end through the running app; publish runtime menu IDs to `ui-test-plugin-commands.log` and add the generic waiter.
- [ ] **T7.4 Runner/CI parity** (→ [C.10](#c10-test-plan-and-parity)): add engine tests and the FTP-interface and UI tests to `scripts/runtests.ps1` and to `.github/workflows/pr-msbuild.yml` (and the nightly workflows if a soak applies) with identical inputs, filters, ordering, and skip policy; add the installer payload guard for `mcpsrv.spl`, the lang modules, and `mcpsrv-stdio.exe` in `tools/prepare_installer.ps1`.
- [ ] **T7.5 Documentation**: `README.md`, `architecture.md`, `testing.md`, and `tests/FileManager.UiTests/README.md` updated; the new `ftp-improvements.md` line for the automation interface if that file tracks FTP work.

## Phase 8 — Final validation

- [ ] **T8.1** Run the full `scripts/runtests.ps1` under pipeline conditions (release parity) and report the invocation and result, including any failures, skips, or unavailable prerequisites (AGENTS.md).
- [ ] **T8.2** Manual acceptance: the A.5.1 flow and the A.1 motivating request complete end to end against a real saved FTP bookmark and a network share, with the audit log and guards observed.

## B.9 Definition of done

- [ ] The server starts off by default, binds loopback-only, and gates tools on the session token.
- [ ] `fs_list`/`fs_stat`/`fs_copy`/`fs_move`/`fs_delete`/`fs_mkdir` work on local, UNC, and FTP paths; disk↔FTP transfers download and upload correctly.
- [ ] `ftp_list_bookmarks` enumerates saved hosts without exposing passwords; `ftp_open`/transfers operate against a bookmark by handle using stored credentials.
- [ ] Delete/overwrite are guarded; writes are confined to the root allowlist; every call is audited; no secret appears in any output or log.
- [ ] Stop, unload, and shutdown abort cleanly and leave no partial target under a final name.
- [ ] English and Polish resources and help are complete.
- [ ] All new checks run in `runtests.ps1` and GitHub Actions with identical inputs; the full regression run passes.

---

# Part C — Normative reference

## C.1 Feasibility and architecture

### C.1.1 Verdict

The plug-in architecture is **practical and technically feasible** for the whole v1 scope. Evidence from the SDK and existing plug-ins:

| Need | SDK / code facility | Reference |
| --- | --- | --- |
| Command in Plugins menu, always enabled | `CSalamanderConnectAbstract::AddMenuItem` | `src/plugins/shared/spl_base.h`; precedent `src/plugins/ftp/ftp.cpp:1016` |
| Execute command on the main thread | `CPluginInterfaceForMenuExtAbstract::ExecuteMenuItem` | `src/plugins/shared/spl_menu.h` |
| Read pane paths and kinds (main thread) | `GetPanelPath` | `src/plugins/shared/spl_gen.h:1376` |
| Point a pane at a disk path | `ChangePanelPathToDisk` | `spl_gen.h:1701` |
| Point a pane at an FTP path | `ChangePanelPathToPluginFS(panel, "ftp", "user@host:port/path", …)` | `spl_gen.h:1752` |
| Simple move/rename on disk | `SalMoveFile` | `spl_gen.h:1111` |
| Post a plug-in command from a worker to the main thread | `PostMenuExtCommand(id, waitForSalIdle)` | `spl_gen.h:1962` |
| Post a core command (copy/move/delete/refresh) | `PostSalamanderCommand(SALCMD_COPY=40, MOVE=41, DELETE=43, REFRESH=71)` | `spl_gen.h:616-626`, `:2395` |
| Refresh panes after an operation (any thread) | `PostChangeOnPathNotification` | `spl_gen.h` (near `:1940`) |
| Configuration persistence | `LoadConfiguration`/`SaveConfiguration` with `CSalamanderRegistryAbstract` | `spl_base.h`; precedent `src/plugins/checksum/checksum.cpp` |
| Localized UI and help | `LoadLanguageModule`, `LoadStr`, `OpenHtmlHelp`, `.slg` modules | precedent `src/plugins/checksum/checksum.cpp` |
| Plug-in threads with cooperative stop | `CThreadQueue::StartThread(CThreadQueueStopBody, …)`, `CThread`, `CPluginThreadOwner` | `src/plugins/shared/auxtools.h`, `src/plugins/shared/plugin_thread_owner.h` |
| Loopback sockets, TLS patterns | FTP plug-in socket layer | `src/plugins/ftp/sockets.cpp`, `ssl.cpp` |
| FTP file system registered as `ftp:`/`ftps:` | `AddFSName` | `src/plugins/ftp/ftp.cpp:359-367` |
| Saved FTP hosts with encrypted passwords | `CFTPServer`, `CFTPServerList`, `EnsurePasswordCanBeDecrypted` | `src/plugins/ftp/ftp.h:497,618` |
| FTP transfer engine (reused by the automation interface) | worker/queue operations | `src/plugins/ftp/operats1.cpp`–`operatsb.cpp` |
| UI-test access to plug-in commands | runtime menu IDs published to `ui-test-plugin-commands.log` | precedent used by other plug-ins; see `handoff-spec.md` C.1.1 |
| Shipping | installer stages all plug-in build outputs recursively | `tools/prepare_installer.ps1`, `Installer/setup.iss` |

Constraints the design accommodates:

- **No callable copy engine for plug-ins.** `CSalamanderForOperationsAbstract` exposes only progress and `MoveFiles` (`src/plugins/shared/spl_com.h:848`). The core F5/F6 engine, reachable via `PostSalamanderCommand(SALCMD_COPY)`, is **interactive** (target prompt, overwrite confirmation) and has no silent public variant. Therefore disk/UNC operations are self-implemented in the bridge (D-03), and FTP operations go through a non-interactive FTP-plug-in entry point (D-04), not through posted core commands. `PostSalamanderCommand`/`ChangePanelPathTo*` remain available for the optional "reflect this in a panel" convenience, never as the operation mechanism.
- **Main-thread/message-loop binding.** SDK calls run on the main thread only; MCP requests arrive on worker threads and are marshalled (D-08).
- **Saved FTP hosts are private to the FTP plug-in.** There is no SDK accessor and no public stable bookmark UID; a first-party, versioned interface exported from `ftp.spl` is the correct seam (D-04, [C.4](#c4-ftp-automation-interface)).
- **UTF-8 `char*` SDK boundary** with bounded buffers (panel paths up to `2 * MAX_PATH` bytes). The bridge converts at the boundary and works internally in UTF-16 with `\\?\` long paths.
- Plug-ins run in-process; the protocol engine is defensive (bounded parsers, no recursion on input, cooperative cancellation, no unbounded waits on the UI thread).

### C.1.2 Alternatives considered

| Alternative | Assessment | Outcome |
| --- | --- | --- |
| External managed-language MCP adapter (TypeScript/C#/Python + official MCP SDK) that drives the app over a private loopback command channel | Fastest path to a conformant MCP implementation and clean stdio support; but adds a second runtime and packaging surface, splits logic across languages, and weakens the project's deterministic native-test story. | Deferred. The native server is primary; the stdio proxy (D-02) covers stdio-only clients without a managed runtime. |
| Build on the automation plug-in's OLE object model (`src/plugins/automation`) exposed via COM/ROT | Reuses an existing marshalled object model; but it is an in-process scripting host, not a connectable out-of-proc server, it is panel-centric, and it has no notion of FTP bookmarks. | Rejected. The bridge reuses the *techniques* (main-thread marshalling, worker threads), not the COM surface. |
| Drive copy/move via `PostSalamanderCommand(SALCMD_COPY/MOVE)` for all path kinds | Reuses the real engine uniformly; but it is interactive and cannot run headlessly, and it is not deterministically testable. | Rejected for the operation mechanism; retained only as optional panel reflection. |
| Core feature in `salamand.exe` (new `CM_*` command) | Reuses the durable copy engine and journaling, but couples a network server and an agent-facing surface into the core, cannot be disabled or unloaded, and enlarges the attack surface of the main binary. | Rejected. |
| Add a non-interactive copy-plan method to the SDK (`CSalamanderGeneralAbstract`) | Would give plug-ins the core engine, but changes the SDK ABI (`spl_vers.h`, version negotiation) and every consumer, for small benefit here. | Deferred; revisit only if several plug-ins need core copying. |

### C.1.3 Component view

```mermaid
flowchart LR
    Client["MCP client\n(AI assistant, etc.)"] -->|Streamable HTTP, loopback| Listener
    Client -. stdio .-> Proxy["mcpsrv-stdio.exe"]
    Proxy -->|loopback| Listener
    subgraph Bridge["mcpsrv.spl"]
        subgraph Workers["Plug-in workers (stop-aware)"]
            Listener["Loopback HTTP/SSE listener"] --> Dispatch["JSON-RPC / MCP dispatcher"]
            Dispatch --> Tools["Tool handlers"]
            Tools --> DiskOps["Disk/UNC ops (Win32 \\?\\)"]
            Tools --> Audit["Audit log"]
        end
        Marshal["Main-thread marshaller\n(hidden window / PostMenuExtCommand)"]
    end
    Tools -->|ftp: paths & ftp_* tools| FtpIf["IFTPAutomation\n(GetFTPAutomationInterface)"]
    subgraph Ftp["ftp.spl"]
        FtpIf --> FtpEngine["operats*.cpp engine\n+ saved bookmarks (encrypted)"]
    end
    DiskOps -. optional panel reflect .-> Marshal
    Marshal --> Host["salamand.exe (main thread)\nGetPanelPath / ChangePanelPathTo* /\nPostSalamanderCommand / PostChangeOnPathNotification"]
```

## C.2 Change inventory and source layout

### C.2.1 Files to add or modify

| Path | Change | Purpose |
| --- | --- | --- |
| `src/plugins/mcpsrv/**` | Add | Bridge plug-in: entry, protocol engine, disk ops, FTP adapter, UI, resources, help, projects |
| `src/plugins/mcpsrv-stdio/**` | Add | stdio proxy executable and project |
| `src/plugins/ftp/**` | Modify | Add and export the FTP automation interface (`GetFTPAutomationInterface`, `IFTPAutomation`); `ftp.def` export |
| `src/vcxproj/salamand.sln` | Modify | Add `mcpsrv`, `lang_mcpsrv`, `lang_pl_mcpsrv`, `mcpsrv-stdio` |
| `src/plugins/shared/baseaddr_x64.txt`, `baseaddr_x86.txt` | Modify | Debug base addresses (T0.1) |
| `src/svg.cpp` | Modify | Plug-in icon mapping in `GetPluginSVGName` |
| `src/res/toolbars/PluginMcpsrv.svg`, `24/…`, `32/…` | Add | Plug-in icon |
| `help/src/compileall.bat`, `help/src/salamand.hhc` | Modify | Compile and merge plug-in help |
| `tests/McpEngineTests/**` | Add | Native protocol/path/guard tests |
| `tests/FileManager.UiTests/McpServerUiTests.cs` | Add | UI/integration tests |
| `tests/FileManager.UiTests/Infrastructure/*` | Modify | Generic plug-in-command waiter; runtime staging |
| `run-ui-tests.ps1` | Modify | Stage the bridge (and `mcpsrv-stdio.exe`) into the runner runtime |
| `scripts/runtests.ps1` | Modify | Engine tests, FTP-interface tests (LiveFtp-gated), UI tests |
| `.github/workflows/pr-msbuild.yml` (+ nightly if a soak applies) | Modify | New build/test steps |
| `tools/prepare_installer.ps1` | Modify | Required-payload guard for the new outputs |
| `README.md`, `architecture.md`, `testing.md`, `ftp-improvements.md`, `tests/FileManager.UiTests/README.md` | Modify | Documentation |

### C.2.2 Source layout

```text
src/plugins/mcpsrv/
  mcpsrv.cpp, mcpsrv.h             entry point, CPluginInterface, CPluginInterfaceForMenuExt, config
  mcpsrv.def                       exports
  mcpsrv.rc, mcpsrv.rc2            version, menu bitmap
  mcpsrv.rh, mcpsrv.rh2            command IDs, IDH_* help IDs
  versinfo.rh2
  precomp.h, precomp.cpp           PCH for host-facing files only
  server/
    listener.cpp/.h                WinSock loopback HTTP/1.1 + SSE listener (patterns from ftp/sockets.cpp)
    http_session.cpp/.h            per-connection HTTP framing, SSE stream
    marshal.cpp/.h                 main-thread marshaller (hidden window + custom message)
    fileops_win.cpp/.h             IFileOps: Win32 \\?\ list/stat/copy/move/delete/mkdir
    ftpops_bridge.cpp/.h           IFtpOps: resolve + call IFTPAutomation
    audit.cpp/.h                   append-only rotating audit log
    security.cpp/.h                token, loopback check, root allowlist, guards
    sdk_strings.cpp/.h             UTF-8/UTF-16 boundary, long paths
  ui/
    ui_thread.cpp/.h               plug-in UI thread, message loop, single-window guard
    dlg_status.cpp/.h              IDD_MCP_STATUS (endpoint, token, connections, audit tail)
    dlg_config.cpp/.h              IDD_MCP_CONFIG
  engine/                          host-independent (no SDK headers)
    jsonrpc, mcp_session, tools, path_kind, mcp_model,
    mcp_engine.h                   umbrella header with host seams (C.2.3)
  lang/lang.rc, lang.rc2, lang.rh
  lang/pl/lang_pl.rc, lang_pl.rc2
  help/mcpsrv.hhp, .hhc, .hhk, compile.bat, hh/mcpsrv/*.htm
  vcxproj/mcpsrv.vcxproj(.filters), mcpsrv.props, lang_mcpsrv.vcxproj, lang_mcpsrv.props, lang_pl_mcpsrv.vcxproj
src/plugins/mcpsrv-stdio/
  main.cpp                         stdio↔loopback proxy
  vcxproj/mcpsrv-stdio.vcxproj
```

### C.2.3 Engine interfaces

```cpp
// Host-independent seams; the plug-in supplies Win32/host/FTP implementations, tests supply doubles.
struct IMcpTransport {                 // owns sockets/SSE; engine writes frames, reads frames
    virtual void Send(const std::string& jsonFrame) = 0;        // response or server->client notification
    virtual bool StopRequested() = 0;
};
struct IMcpAudit {
    virtual void Record(const AuditEntry& e) = 0;               // never receives secrets
};
struct IMcpProgress {
    virtual void Report(uint64_t done, uint64_t total, const std::wstring& item) = 0;
    virtual bool StopRequested() = 0;
};
struct IFileOps {                      // disk + UNC, implemented in the bridge (D-03)
    virtual ListResult   List(const PathSpec&) = 0;
    virtual StatResult   Stat(const PathSpec&) = 0;
    virtual OpResult     Copy(const PathSpec& src, const PathSpec& dst, OpFlags, IMcpProgress&) = 0;
    virtual OpResult     Move(const PathSpec& src, const PathSpec& dst, OpFlags, IMcpProgress&) = 0;
    virtual OpResult     Delete(const PathSpec&, OpFlags, IMcpProgress&) = 0;
    virtual OpResult     MakeDir(const PathSpec&) = 0;
};
struct IFtpOps {                       // backed by IFTPAutomation (D-04)
    virtual BookmarkList ListBookmarks() = 0;                    // no passwords
    virtual OpenResult   Open(BookmarkHandle) = 0;
    virtual ListResult   List(BookmarkHandle, const std::string& remotePath) = 0;
    virtual OpResult     Download(BookmarkHandle, const std::string& remote, const PathSpec& local, OpFlags, IMcpProgress&) = 0;
    virtual OpResult     Upload(BookmarkHandle, const PathSpec& local, const std::string& remote, OpFlags, IMcpProgress&) = 0;
    virtual OpResult     Delete(BookmarkHandle, const std::string& remote, OpFlags, IMcpProgress&) = 0;
    virtual OpResult     MakeDir(BookmarkHandle, const std::string& remote) = 0;
};
```

The dispatcher (`engine/mcp_session` + `engine/tools`) depends only on these seams, so protocol conformance, schema validation, path confinement, and guard logic are tested without sockets, the host, or the FTP plug-in.

## C.3 MCP protocol surface

### C.3.1 JSON-RPC and framing

- JSON-RPC 2.0 over Streamable HTTP: client POSTs a single request object to `/mcp`; the server replies with a single response object, and MAY open a `text/event-stream` for server→client notifications (progress) correlated by request id. JSON-RPC **batches are rejected** (`-32600`), per current MCP guidance.
- Parsing uses the repository's bounded JSON facilities; limits (max body size, max depth, max string) are enforced and over-limit input returns `-32600`/`-32700` without over-allocating.
- Every internal failure maps to a JSON-RPC error with a stable code; tool-level failures are returned as MCP tool results with `isError: true`, not transport errors ([C.3.5](#c35-errors)).

### C.3.2 Lifecycle and capabilities

- `initialize`: negotiate `protocolVersion`; advertise `serverInfo` (name "FileManager MCP Server", version) and `capabilities.tools` with `listChanged: false` for v1. `initialized` notification completes the handshake.
- `ping` supported. `shutdown`/transport close stops the session and aborts its in-flight operations.
- Version mismatch returns the server's supported version and does not proceed.

### C.3.3 Tool catalogue

All path arguments are strings classified per [C.3.4](#c34-path-model). `overwrite` and `recursive`/`allowDelete` default **false** (D-07). Sizes are bytes; times are ISO-8601 UTC.

| Tool | Input (summary) | Result | Notes |
| --- | --- | --- | --- |
| `fs_list` | `path`, optional `glob`, `maxEntries` | array of `{name, kind, size, mtime, attrs}` | disk, UNC, or `ftp:` |
| `fs_stat` | `path` | `{exists, kind, size, mtime, attrs}` | — |
| `fs_copy` | `source`, `target`, `overwrite?` | `{bytesCopied, verified}` | any kind → any kind; disk↔ftp = transfer |
| `fs_move` | `source`, `target`, `overwrite?` | `{moved}` | cross-volume/kind = copy+delete |
| `fs_delete` | `path`, `recursive?`, `allowDelete` (required true to proceed) | `{deleted}` | guarded; refuses reparse traversal unless flagged |
| `fs_mkdir` | `path` | `{created}` | creates intermediate dirs |
| `ftp_list_bookmarks` | — | array of `{handle, name, host, port, user, protocol, savePassword}` | **never** returns a password |
| `ftp_open` | `handle` | `{connected, initialPath}` | establishes a session using stored credentials; errors `interactiveRequired` if none |
| `ftp_list` | `handle`, `remotePath` | directory listing | convenience over `fs_list` on an `ftp:` path |

`fs_copy`/`fs_move` with one disk and one `ftp:` endpoint perform download/upload via `IFtpOps`; a `handle` form of the transfer tools is also accepted so a client can transfer against a saved host without composing an `ftp://` URL.

### C.3.4 Path model

- **disk**: an absolute Windows path, local (`C:\…`) or UNC (`\\server\share\…`). Normalized to `\\?\` internally. Relative, device (`\\.\`), and ambiguous forms are rejected.
- **ftp / ftps**: a path the FTP plug-in understands, either `ftp://user@host:port/remote` or — preferred for saved hosts — a `handle` from `ftp_list_bookmarks` plus a `remotePath`. The bridge does not parse FTP URLs itself; it passes the user-part to `IFTPAutomation` / `ChangePanelPathToPluginFS(panel, "ftp", userPart, …)` (`spl_gen.h:1752`), reusing the FTP plug-in's own parsing.
- A single operation has at most two endpoints; both-ftp transfers name the bookmark(s) explicitly.

### C.3.5 Errors

| Condition | Surface | Code |
| --- | --- | --- |
| Malformed/oversized frame, batch | JSON-RPC error | `-32700` / `-32600` |
| Unknown method/tool | JSON-RPC error | `-32601` |
| Schema-invalid arguments | JSON-RPC error | `-32602` |
| Missing/invalid token | HTTP 401 + JSON-RPC error | `-32001` (auth) |
| Non-loopback peer | connection refused | — |
| Path outside allowlist, guard not set, destructive refused | tool result `isError:true` with a stable `code` string | — |
| FTP bookmark needs interactive input | tool result `isError:true`, `code:"interactiveRequired"` | — |
| I/O or FTP protocol failure | tool result `isError:true`, `code` + message (secrets redacted) | — |

## C.4 FTP automation interface

A private, versioned, in-process C++ interface exported from `ftp.spl` and consumed only by first-party plug-ins. It is **not** part of the published SDK.

### C.4.1 Interface identity and versioning

- `ftp.spl` exports `IFTPAutomation* WINAPI GetFTPAutomationInterface(int requestedVersion)`; `ftp.def` lists the export. The bridge resolves it via `GetModuleHandle("ftp.spl")` + `GetProcAddress` after confirming the FTP plug-in is loaded (T0.4). Resolution MUST be order-independent.
- The interface carries an integer version. The bridge requests the version it was built for; `ftp.spl` returns an interface it can satisfy or `nullptr` if `requestedVersion` is unsupported, and the bridge degrades to "FTP unavailable". New methods are only ever appended; existing method signatures are frozen (ABI stability between two separately built DLLs).
- A one-line comment at the export documents the ABI-freeze invariant (AGENTS.md source-change rule).

### C.4.2 Bookmark enumeration

```cpp
struct FTPBookmarkInfo {           // NO password field, by construction
    int    handle;                 // stable for the life of the FTP plug-in session
    char   name[/*bounded*/];      // display name
    char   host[/*bounded*/];
    int    port;
    char   user[/*bounded*/];      // may be "anonymous"
    int    protocol;               // 0 = FTP, 1 = FTPS (explicit/implicit per existing config)
    bool   savePassword;           // whether a usable stored credential exists
};
virtual int  WINAPI EnumBookmarks(FTPBookmarkInfo* buf, int bufCount) = 0;   // returns count; buf==null => count only
virtual bool WINAPI ResolveBookmark(int handle, FTPBookmarkInfo* out) = 0;
```

Enumeration reads the FTP plug-in's `CFTPServerList` (`ftp.h:618`). It MUST NOT return, log, or otherwise expose the encrypted or decrypted password. `savePassword` tells the bridge whether a headless open is possible.

### C.4.3 Non-interactive operations

```cpp
virtual int WINAPI OpenSession(int handle, IFTPAutoProgress* progress, int* sessionOut) = 0; // uses stored credential
virtual int WINAPI List(int session, const char* remotePath, IFTPListSink* sink) = 0;
virtual int WINAPI Download(int session, const char* remote, const wchar_t* localLongPath, int flags, IFTPAutoProgress*) = 0;
virtual int WINAPI Upload  (int session, const wchar_t* localLongPath, const char* remote, int flags, IFTPAutoProgress*) = 0;
virtual int WINAPI Delete  (int session, const char* remote, int flags, IFTPAutoProgress*) = 0;
virtual int WINAPI MakeDir (int session, const char* remote) = 0;
virtual void WINAPI CloseSession(int session) = 0;
```

- Implemented by reusing the FTP plug-in's existing operation engine (`operats*.cpp`), path parsing, and TLS (`ssl.cpp`). Credentials are obtained internally through `CFTPServer::EnsurePasswordCanBeDecrypted` (`ftp.h`); if decryption needs a one-time user action or the bookmark has no stored password, the method returns `interactiveRequired` and performs nothing.
- Every method runs on the FTP plug-in's own worker threads, honours `IFTPAutoProgress::StopRequested()`, and never shows modal UI (headless contract). Errors are returned as codes with messages that **exclude** credentials; the FTP plug-in's existing log already masks passwords (`ctrlcon.h`).
- `flags` carry overwrite/guard bits mirroring [C.3.3](#c33-tool-catalogue); the FTP side enforces them too (defence in depth).

## C.5 Plug-in host integration

### C.5.1 Identity, entry, and registration

| Item | Value |
| --- | --- |
| DLL | `plugins\mcpsrv\mcpsrv.spl` |
| Display name (`IDS_PLUGINNAME`) | "MCP Server" (localized) |
| Internal name (`/* do not translate! */`) | `MCPServer` |
| Functions | `FUNCTION_CONFIGURATION \| FUNCTION_LOADSAVECONFIGURATION` |
| Help file | `mcpsrv.chm` |
| Required version | `SalamanderPluginGetReqVer` returns `LAST_VERSION_OF_SALAMANDER`; entry rejects older hosts with `REQUIRE_LAST_VERSION_OF_SALAMANDER` |

### C.5.2 Menu commands

| ID (frozen) | Constant | Menu text (EN) | `callGetState` | `state_or` | `state_and` |
| --- | --- | --- | --- | --- | --- |
| 1 | `CMD_START` | `&Start Server` | TRUE (enabled when stopped) | `MENU_EVENT_TRUE` | `0` |
| 2 | `CMD_STOP` | `S&top Server` | TRUE (enabled when running) | `MENU_EVENT_TRUE` | `0` |
| 3 | `CMD_STATUS` | `Server &Status...` | FALSE | `MENU_EVENT_TRUE` | `0` |
| 4 | `CMD_COPY_TOKEN` | `&Copy Token` | TRUE (enabled when running) | `MENU_EVENT_TRUE` | `0` |
| 5 | `CMD_CONFIG` | `C&onfiguration...` | FALSE | `MENU_EVENT_TRUE` | `0` |
| 100 | `CMD_INTERNAL_APPLY` | not in menu; posted via `PostMenuExtCommand(CMD_INTERNAL_APPLY, TRUE)` to run a marshalled SDK call on the main thread | — | — | — |

All items use `MENU_SKILLLEVEL_ALL`. `ExecuteMenuItem` returns `FALSE` (never clears the panel selection).

### C.5.3 Threading and lifetime

1. **Main thread** (`ExecuteMenuItem`, and `CMD_INTERNAL_APPLY`): the only place SDK calls run. The marshaller drains a queue of SDK actions (`GetPanelPath`, `ChangePanelPathTo*`, `PostSalamanderCommand`, `PostChangeOnPathNotification`) requested by workers, each under a critical section, and signals completion. No disk, socket, or FTP I/O on the main thread.
2. **Single server instance**: one listener at a time; Start when running is a no-op that focuses the status window.
3. **UI thread**: started through `CThread`/`CThreadQueue` (pattern in `src/plugins/checksum/dialogs.cpp`); `CoInitializeEx(COINIT_APARTMENTTHREADED)`; modeless, owner-less top-level status/config windows; honours `SALCFG_ALWAYSONTOP`; `CWindowQueue`; its own message loop; ends with its last window.
4. **Workers**: the listener/accept loop and each operation run on `CThreadQueue` worker threads; `CoInitializeEx(COINIT_MULTITHREADED)` where COM is needed. Workers touch no HWND except `PostMessage`; results move as heap objects owned by the message. SDK work is requested via the main-thread marshaller; FTP work is requested via `IFTPAutomation` (its own workers).
5. **Release**: `Release(parent, force)` stops the listener, cancels operations (`CThreadQueue::KillAll(force, 5000, 2000)`), closes windows (`CWindowQueue::CloseAllWindows(force)`), and closes any open FTP sessions. If an operation is running and `force == FALSE`, inform the user and return `FALSE`. Under `IsCriticalShutdown()` no UI is shown.
6. The plug-in creates no threads except through `CThreadQueue`/`CPluginThreadOwner` (ratchet `verify-no-new-raw-thread-creation.ps1`) and never calls `TerminateThread`.

## C.6 Security, privacy, and reliability

### C.6.1 Transport

- The listener binds **only** `127.0.0.1` (and optionally `[::1]`), on an ephemeral port by default or a fixed configured port. Any connection whose peer address is not loopback is closed immediately.
- Hand-written HTTP/1.1 + SSE on WinSock (patterns from `src/plugins/ftp/sockets.cpp`); no `http.sys` reservation, no admin.
- `mcpsrv-stdio.exe` connects to the same loopback endpoint with the token; it holds no logic beyond framing and forwarding.

### C.6.2 Authentication and binding

- On Start, the plug-in mints a cryptographically random **session token** (Windows CNG). A client MUST send it (e.g. `Authorization: Bearer <token>`); requests without it get HTTP 401. The token is shown in the status window and copyable; it is never written to the audit log in full (prefix only).
- The token changes on every Start. Stopping invalidates it.

### C.6.3 Path confinement and guards

- **Root allowlist**: a configurable set of disk roots; any `disk` write (copy/move/delete/mkdir target, delete path) outside the union of allowed roots is refused. Reads MAY be allowed more broadly but default to the allowlist. Confinement is checked on the normalized `\\?\` path after resolving `..`, 8.3, and symlink/junction targets; UNC targets must be explicitly allowed.
- **Guards** (D-07): `fs_delete` requires `allowDelete:true`; overwriting an existing target requires `overwrite:true`; recursive delete requires `recursive:true` and will not cross a directory reparse point without a further explicit flag. FTP deletes carry the same flags to `IFTPAutomation`.

### C.6.4 Audit log

- Append-only, rotating file (location and size configurable). Each entry: timestamp, token prefix, tool, normalized paths and/or bookmark handle+name, flags, outcome, bytes, duration. **No password, no token, no decrypted secret** ever appears. The FTP leg additionally uses the FTP plug-in's existing (password-masked) log.

### C.6.5 Reliability

- A cancelled or failed disk copy never leaves a partial target under the final name (write to a temp name, verify, rename-publish; mirrors `handoff` and `src/common/relative_file_operations.h`). FTP transfers rely on the FTP engine's existing resume/overwrite semantics, surfaced through flags.
- No unbounded wait on any thread; all waits are stop-aware. Malformed protocol input cannot crash, hang, or over-allocate (bounded parsing, T1.1).

## C.7 Configuration persistence

Stored via `LoadConfiguration`/`SaveConfiguration` (`CSalamanderRegistryAbstract`), precedent `src/plugins/checksum/checksum.cpp`:

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `Version` | int | 1 | config schema version |
| `AutoStart` | int | 0 | start the server on plug-in load |
| `PortMode` | int | 0 | 0 = ephemeral, 1 = fixed |
| `Port` | int | 0 | fixed port when `PortMode==1` |
| `AllowRoots` | string | empty | newline/`;`-separated allowed disk roots |
| `ReadBeyondRoots` | int | 0 | allow reads outside the allowlist |
| `DefaultOverwrite` | int | 0 | never defaults to true |
| `AuditPath` | string | profile path | audit-log file |
| `AuditMaxKB` | int | 4096 | rotation threshold |

The session token is **never** persisted.

## C.8 User interface

- General: modeless, owner-less, DPI-aware, honours always-on-top, standard WinLib dialog patterns, full localization, `IDH_*` help on every control group.
- **Status window** (`IDD_MCP_STATUS`): running/stopped indicator; endpoint URL (read-only, copyable); token (masked by default, reveal + copy); active connection count; a bounded live tail of the audit log; Start/Stop buttons.
- **Configuration dialog** (`IDD_MCP_CONFIG`): port mode/port; auto-start; root-allowlist editor (add/remove, validated to existing roots); read-beyond-roots toggle with a warning; audit path and rotation; a note that destructive operations are always guarded.

## C.9 Change to `ftp.spl` — summary of impact

- Add `IFTPAutomation`, `GetFTPAutomationInterface`, and the `ftp.def` export; implement enumeration over `CFTPServerList` and the operation methods over `operats*.cpp` with the headless contract ([C.4](#c4-ftp-automation-interface)).
- No change to the FTP plug-in's user-facing behaviour, FS registration (`ftp.cpp:359-367`), on-disk config format, or interactive flows. The interface is additive and inert unless a caller resolves it.
- The ABI-freeze and password-redaction invariants carry nearby comments (AGENTS.md). FTP-plug-in tests gain the enumeration-redaction and headless-operation cases.

## C.10 Test plan and parity

### C.10.1 Native engine tests (`tests/McpEngineTests`)

- JSON-RPC framing and limits; MCP handshake and version negotiation; `tools/list` schema; `tools/call` argument validation; path classification and confinement (escapes, UNC, reparse, 8.3); guard enforcement; error mapping. Driven entirely against the host seams ([C.2.3](#c23-engine-interfaces)).

### C.10.2 FTP interface tests

- Bookmark enumeration never yields a password; `OpenSession` with a stored-password fixture succeeds; without one returns `interactiveRequired`; list/download/upload/delete/mkdir against a loopback FTP fixture. Categorized `LiveFtp` so they stay out of the default blocking inventory (`scripts/runtests.ps1` default `NUnitFilter = 'TestCategory!=Quarantined&TestCategory!=LiveFtp'`).

### C.10.3 UI / integration tests (`tests/FileManager.UiTests/McpServerUiTests.cs`)

- Start/stop; a call without a token is rejected; a non-loopback bind is never attempted; a disk `fs_copy` and an FTP `Download` via a saved bookmark complete end to end through the running app. Runtime menu IDs published to `ui-test-plugin-commands.log`; use the generic `WaitForPluginCommand`.

### C.10.4 Parity matrix

| Check | `scripts/runtests.ps1` | GitHub Actions |
| --- | --- | --- |
| Build `mcpsrv`, `lang_*`, `mcpsrv-stdio` (`v145`, release parity) | yes | `pr-msbuild.yml` |
| Native engine tests | yes | `pr-msbuild.yml` |
| FTP-interface tests (`LiveFtp`, opt-in) | yes (opt-in) | nightly/opt-in only |
| UI tests (isolated runtime) | yes | `pr-msbuild.yml` |
| Installer payload guard for the new outputs | yes (release pipeline) | `build-installer.yml` |

Both paths MUST use identical inputs, filters, ordering, and skip policy. Completion requires a full `scripts/runtests.ps1` run under pipeline conditions, reported with invocation and result (AGENTS.md).

## C.11 Performance budgets

| Operation | Budget |
| --- | --- |
| `tools/list` round trip | < 10 ms on an idle loopback |
| `fs_list` of 10 000 entries (local NVMe) | < 1 s |
| Disk copy throughput | within 10% of a straight `CopyFileExW` of the same bytes |
| Server stop / plug-in unload with no active operation | < 200 ms |
| Cancellation latency of an in-flight operation | < 500 ms to acknowledge, then prompt cleanup |

## C.12 Security review checklist (pre-merge)

- [ ] Listener binds loopback only; a scripted non-loopback connection is refused.
- [ ] No tool callable without a valid token; token never fully logged; token not persisted.
- [ ] No password (encrypted or decrypted) crosses the MCP boundary, appears in any tool result, or in the audit log.
- [ ] Writes outside the root allowlist are refused; delete/overwrite/recursive require explicit flags; reparse traversal gated.
- [ ] Malformed/oversized/batched protocol input cannot crash, hang, or over-allocate.
- [ ] `Release`/shutdown abort cleanly; no partial target under a final name; no leaked FTP session or socket.

## C.13 Risks and open items

| ID | Risk / item | Disposition |
| --- | --- | --- |
| R-01 | FTP automation interface is new native work in the FTP engine; the engine is complex and historically interactive. | Scope v1 to list/stat/download/upload/delete/mkdir reusing existing `operats*.cpp` code paths; add a headless flag rather than a parallel engine; cover with the loopback FTP fixture. |
| R-02 | A saved bookmark without a stored password (or needing a one-time decrypt prompt) cannot run headlessly. | Return `interactiveRequired`; document that the user opens it once interactively or enables password saving (A.5.5). Do not prompt from a worker. |
| R-03 | Hand-written HTTP/SSE may miss protocol edge cases vs. a library. | Keep the surface minimal (single endpoint, no batch, bounded framing); conformance tests (T1.x); the stdio proxy covers clients that dislike the HTTP transport. |
| R-04 | Exposing credentialed file + FTP operations to an agent is inherently risky. | Off by default, loopback-only, token-gated, allowlist, guards, audit (D-06/D-07, C.6, C.12). |
| R-05 | `http.sys` vs. WinSock choice; `http.sys` needs an admin URL reservation on some configurations. | WinSock loopback chosen (D-02) precisely to avoid admin and the runner constraint. |
| O-01 | Managing bookmarks (create/edit) via MCP. | Deferred (A.3 non-goal); revisit with an explicit confirmation model. |
| O-02 | Other plug-in file systems (archives, registry, portable, nethood) as MCP endpoints. | Deferred; the `IFileOps`/path-kind seam leaves room. |
| O-03 | Content tools (read/patch text) and a managed-language adapter. | Deferred (C.1.2). |

## C.14 References

- SDK: `src/plugins/shared/spl_base.h`, `spl_gen.h` (`:616-626`, `:1111`, `:1376`, `:1701`, `:1752`, `:1962`, `:2395`), `spl_com.h:848`, `spl_menu.h`, `src/plugins/shared/auxtools.h`, `plugin_thread_owner.h`.
- FTP plug-in: `src/plugins/ftp/ftp.cpp:359-367` (FS names), `ftp.h:497,618` (`CFTPServer`, `CFTPServerList`), `ctrlcon.h` (password masking), `operats1.cpp`–`operatsb.cpp` (engine), `sockets.cpp`, `ssl.cpp`.
- Precedents: `src/plugins/demomenu`, `src/plugins/checksum` (entry/config/threads/UI), `src/common/relative_file_operations.h` (durable publish), `handoff-spec.md` (plug-in spec style, threading D-12, copy-engine constraint C.1.1).
- Build/test/ship: `scripts/runtests.ps1`, `.github/workflows/pr-msbuild.yml`, `build-installer.yml`, `nightly-*.yml`, `tools/prepare_installer.ps1`, `Installer/setup.iss`, `run-ui-tests.ps1`, `AGENTS.md`, `architecture.md`.
- Protocol: Model Context Protocol — lifecycle, tools, and Streamable HTTP transport (match the server's advertised `protocolVersion` to the client's during `initialize`).
