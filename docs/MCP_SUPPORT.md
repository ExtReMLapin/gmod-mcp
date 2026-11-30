# MCP specification support of Garry's Mod MCP servers

<!-- Generated from the website data. Do not edit by hand. -->

gmod-mcp is graded at release 0.3.9; every other server at the commit pinned in docs/comparison/data.json (read 2026-11-14). Code read, nothing executed.

Each cell is read in the server's own code. The SDK only counts for protocol plumbing (version negotiation): a feature counts when the server wires it (registers the handler, emits the notification, returns the field).

## Matrix

| Server | Protocol 2025-06-18 or newer | Version negotiation | Structured results | Tool errors as results | Tool annotations | Tool titles | Tasks | Progress | Cancellation stops the work | Server instructions | Resources | Resource templates or subscriptions | Prompts | Completions | List change notifications | Protocol tests in CI |
|---|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|
| ExtReMLapin/gmod-mcp | yes | yes | yes | yes | yes | yes | yes | yes | partial | yes | yes | yes | yes | yes | yes | yes |
| AmyJeanes/GMod-MCP-Server | yes | yes | no | yes | no | no | no | no | partial | yes | no | no | no | no | yes | partial |
| Sycatle/gmod-mcp | yes | yes | no | yes | no | no | no | no | no | yes | no | no | no | no | no | no |
| TomDotBat/gmcl_mcp | yes | yes | no | yes | no | no | no | no | no | no | no | no | no | no | no | no |
| Pollux12/vscode-gmod-glua-ls | yes | yes | no | yes | yes | yes | no | no | no | yes | no | no | no | no | no | partial |
| Celant/GmodMCP | no | yes | no | yes | no | no | no | no | no | no | no | no | no | no | no | partial |
| Earu/GTerm | yes | yes | no | yes | yes | no | no | no | no | yes | no | no | no | no | no | no |
| mathis1M/gmod-mcp | yes | yes | no | no | no | no | no | no | no | yes | no | no | no | no | no | no |
| unknown-gd/gm_mcp | yes | yes | no | no | no | no | no | no | no | yes | no | no | no | no | no | no |
| BrownJourney/gmod-mcp | yes | yes | no | partial | no | yes | no | no | no | no | no | no | no | no | no | no |
| DBOYttt/gmod-mcp | yes | yes | no | no | no | no | no | no | no | no | no | no | no | no | no | no |
| Shaar-games/gmod_mcp | yes | yes | yes | partial | no | no | no | no | partial | yes | yes | yes | no | no | no | no |
| Avrena/srcds-mcp | yes | yes | no | yes | no | no | no | no | no | yes | no | no | no | no | no | partial |
| beekamai/gmod-mcp | no | yes | no | yes | no | no | no | no | no | no | no | no | no | no | no | no |
| AngelCen14/gmod-mcp | no | yes | no | no | no | no | no | no | no | no | no | no | no | no | no | no |
| WojciechMichna/GmodMCPServer | no | yes | no | no | no | no | no | no | no | no | no | no | no | no | no | no |
| YeqhCorporation/GmodBridgeServer | n/a | n/a | n/a | n/a | n/a | n/a | n/a | n/a | n/a | n/a | n/a | n/a | n/a | n/a | n/a | n/a |
| gaster4432/gmod-mcp-bridge | no | partial | no | yes | no | no | no | no | no | no | no | no | no | no | no | no |
| MarwanDevSpace/mcp-garry-codes | yes | yes | partial | yes | yes | yes | no | no | no | no | yes | no | yes | no | no | partial |
| moonexpr/jaycemod | yes | partial | no | partial | no | no | no | no | no | no | no | no | no | no | no | partial |
| Misakiwww/gmod-vibe-coding | partial | yes | no | no | no | no | no | no | no | no | no | no | no | no | no | partial |
| TiagoMoscoso/Gmod-Mcp | yes | yes | yes | yes | no | no | no | no | no | no | no | no | no | no | no | partial |

## What each column means

- **Protocol 2025-06-18 or newer**: The newest protocol version the server accepts in initialize is 2025-06-18 or later. Partial: 2025-03-26.
- **Version negotiation**: A client asking for a version the server does not know gets a version the server supports. Partial: the server echoes whatever the client asked.
- **Structured results**: Tools declare an outputSchema and return structuredContent. Partial: only one of the two, or on a few tools.
- **Tool errors as results**: A failing tool returns isError with a readable message the agent can act on, not a protocol error. Partial: mixed.
- **Tool annotations**: Tools carry annotations (readOnlyHint, destructiveHint, idempotentHint, openWorldHint).
- **Tool titles**: Tools carry a human-readable title.
- **Tasks**: Long calls can run as MCP tasks: tools/call with a task, then tasks/get and tasks/result.
- **Progress**: The server sends notifications/progress for a request that carries a progress token.
- **Cancellation stops the work**: On notifications/cancelled the server stops the work it started, not only the wait. Partial: some of it stops.
- **Server instructions**: The initialize result carries instructions for the agent.
- **Resources**: resources/list and resources/read with real content.
- **Resource templates or subscriptions**: resources/templates/list, or subscriptions to resource updates.
- **Prompts**: prompts/list and prompts/get.
- **Completions**: completion/complete with the completions capability.
- **List change notifications**: The server tells the client when its tool, resource or prompt list changes.
- **Protocol tests in CI**: The repository's CI runs the official MCP conformance suite or an equivalent protocol suite against the server. Partial: protocol unit tests only.

## Evidence

Paths are relative to each repository at the commit given.

### ExtReMLapin/gmod-mcp

Commit `8454db28f3e6` (release 0.3.9), SDK: none: hand-written C++ (cpp-httplib, nlohmann/json, json-schema-validator).

- Protocol 2025-06-18 or newer: **yes** (2026-07-28 (also 2025-11-25, 2025-06-18, 2025-03-26)): src/mcp_protocol.h:9-10; src/mcp.cpp:667-677; stdio bridge src/bridge/bridge.cpp:624
- Version negotiation: **yes**: initialize picks from the supported list src/mcp.cpp:667-673; 2026-07-28 request with unknown version gets -32022 + supported list src/mcp.cpp:878
- Structured results: **yes**: outputSchema on every tool: declared shapes src/output_schemas.cpp (64 entries) else permissive default src/mcp.cpp:53-58,68-69; structuredContent on every result src/mcp.cpp:301,315; schemas validated against real results tests/native/test_core.cpp:2979
- Tool errors as results: **yes**: isError:true result with structuredContent.error {code,message,details} src/mcp.cpp:297-301; only unknown tool / bad JSON-RPC are protocol errors src/mcp.cpp:703-705
- Tool annotations: **yes**: every tool gets title + openWorldHint src/mcp.cpp:65-66; readOnly/destructive/idempotent hints set per tool src/tools_core.cpp:1094,1232,1257 (45 hint sites in src/tools_*.cpp)
- Tool titles: **yes**: title on every tool src/mcp.cpp:484 (register_tool src/mcp.cpp:65)
- Tasks: **yes**: 2025-11-25 tasks: capability src/mcp.cpp:501, execution.taskSupport src/mcp.cpp:487-488, tools/call with task, tasks/get|cancel|result|list src/mcp.cpp:726-733; 2026-07-28 extension io.modelcontextprotocol/tasks src/tasks.cpp:21; map_load is a task, lua_job/console_wait/events_wait optional src/tools_jobs.cpp:320
- Progress: **yes**: notifications/progress on the response stream when _meta.progressToken is set src/mcp.cpp:965; fed by src/tools_jobs.cpp:154,175, src/tools_session.cpp:62,152
- Cancellation stops the work: **partial**: notifications/cancelled src/mcp.cpp:656 (2026-07-28: stream close src/bridge/bridge.cpp:258-266); game work stops: lua_job sends job_cancel to the game src/tools_jobs.cpp:157-159, map_load src/tools_session.cpp:155, wait_for src/tools_session.cpp:250 [same rule as Shaar-games: lua_job and waits stop, but a map load already started in the engine finishes]
- Server instructions: **yes**: src/mcp.cpp:677 (initialize), :690 (server/discover)
- Resources: **yes**: resources/list + read src/mcp.cpp:735,739; 5 static resources src/resources.cpp:738-750
- Resource templates or subscriptions: **yes**: resources/templates/list: gmod://wiki/{page}, gmod://lua/{path} src/resources.cpp:756-761; subscriptions via 2026-07-28 subscriptions/listen src/mcp.cpp:537-571 (legacy resources/subscribe not offered)
- Prompts: **yes**: prompts/list + prompts/get src/mcp.cpp:750-758; src/prompts.cpp:42
- Completions: **yes**: completions capability src/mcp.cpp:500; completion/complete for prompt and resource-template arguments src/mcp.cpp:606-620,760
- List change notifications: **yes**: stdio bridge sends notifications/{tools,prompts,resources}/list_changed when the game comes back and live lists replace the offline ones src/bridge/bridge.cpp:1012-1023; capability declared true src/bridge/bridge.cpp:613 (the in-game module itself declares false src/mcp.cpp:497-499)
- Protocol tests in CI: **yes**: CI step 'MCP conformance suite' runs tests/conformance/run.py (npx @modelcontextprotocol/conformance 0.2.0-alpha.12) .github/workflows/build.yml:134-147; 2026-07-28 run has no expected failure, 2025-11-25 run lists 8 by-design failures tests/conformance/expected-failures.json:3-21

### AmyJeanes/GMod-MCP-Server

Commit `d06e1faa990e`, SDK: ModelContextProtocol (C# SDK) 2.4.0.

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): server/GModMcpServer/GModMcpServer.csproj:19 (ModelContextProtocol C# SDK 2.4.0); server/GModMcpServer/Program.cs:100-104 AddMcpServer; SDK Server/McpServerImpl.cs initialize handler (answers 2025-11-25 at most through initialize; 2026-07-28 via per-request metadata)
- Version negotiation: **yes** (unknown requested version -> 2025-11-25): SDK 2.4.0 Server/McpServerImpl.cs ConfigureInitialize (~l.700-715): unsupported client version falls back to November2025ProtocolVersion; server created at Program.cs:100
- Structured results: **no**: Program.cs:163-196 and 283-287: Tool built with Name/Description/InputSchema only, no OutputSchema; CallToolResult has Content and IsError, never StructuredContent
- Tool errors as results: **yes**: Program.cs:283-287 IsError = !ok on bridge result; Program.cs:300-304 ErrorResult(IsError=true) for host errors, unknown tool (l.249), timeout (l.292), bridge failure (l.296)
- Tool annotations: **no**: Program.cs:163-168, 191-196: no Annotations on any Tool object
- Tool titles: **no**: Program.cs:163-196: Title never set on Tool
- Tasks: **no**: No tasks capability or tasks/* handlers; Program.cs:98-112 declares only instructions and Tools.ListChanged
- Progress: **no**: No notifications/progress emitted (grep progress in server/GModMcpServer finds none); tools block up to 60 s (Program.cs:307) with no progress
- Cancellation stops the work: **partial** (SDK cancels the request token; bridge wait stops, game work continues): Program.cs:267 passes ct to FileBridge.SendAsync; Bridge/FileBridge.cs:84-101 stops waiting and deletes the unprocessed inbox file; once Lua has picked the request up nothing stops it (job_cancel is a separate tool). SDK handler: McpSessionHandler.cs HandleNotificationAsync CancelledNotification
- Server instructions: **yes**: Program.cs:21-36 ServerInstructionsText, set at Program.cs:101 options.ServerInstructions
- Resources: **no**: Only WithListToolsHandler/WithCallToolHandler registered (Program.cs:103-104); no resources capability
- Resource templates or subscriptions: **no**: No resources at all
- Prompts: **no**: No prompts handlers or capability
- Completions: **no**: No completions handler or capability
- List change notifications: **yes**: Program.cs:106-111 sets Capabilities.Tools.ListChanged = true; Program.cs:512-514 SendNotificationAsync(ToolListChangedNotification) on manifest change; test server/GModMcpServer.Tests/ServerCapabilitiesTests.cs:11-24
- Protocol tests in CI: **partial**: server/GModMcpServer.Tests/ServerCapabilitiesTests.cs:11-24 (capability unit test) run by .github/workflows/ci.yml:63 dotnet test; no official conformance suite

### Sycatle/gmod-mcp

Commit `c96d79b0ebaa`, SDK: @modelcontextprotocol/sdk 1.30.0 (via @projectsociety/mcp-core 0.1.0).

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): src/index.ts:2,76-84 StdioServerTransport + createMcpServer from @projectsociety/mcp-core 0.1.0 (node_modules dist/server.js:35 McpServer); @modelcontextprotocol/sdk 1.30.0 pinned pnpm-lock.yaml:11-13; SDK types.js:2 LATEST_PROTOCOL_VERSION='2025-11-25'
- Version negotiation: **yes** (unknown -> 2025-11-25): @modelcontextprotocol/sdk 1.30.0 server/index.js:263 (unsupported requested version -> LATEST_PROTOCOL_VERSION); pnpm-lock.yaml:11-13
- Structured results: **no**: No tool defines outputSchema (grep outputSchema src/ finds nothing); mcp-core dist/server.js:40,66 only forwards one if a def has it
- Tool errors as results: **yes**: @projectsociety/mcp-core 0.1.0 dist/server.js:57,75 textResult(..., true) -> isError:true for guarded-call refusals and handler exceptions; used via src/mcp/server.ts:6
- Tool annotations: **no**: mcp-core dist/server.js:42 sets annotations:{title:def.name} only; no readOnlyHint/destructiveHint/idempotentHint/openWorldHint anywhere in src/
- Tool titles: **no**: mcp-core dist/server.js:42 puts title inside annotations (= tool name), not the tool-level title field; no human title in src/tools/*
- Tasks: **no**: No tasks capability or handlers; McpServer constructed without tasks (mcp-core dist/server.js:35)
- Progress: **no**: No notifications/progress emitted; handler signature (args) ignores extra/progressToken (mcp-core dist/server.js:43)
- Cancellation stops the work: **no**: SDK 1.30.0 shared/protocol.js:27 handles notifications/cancelled and aborts the request signal, but mcp-core dist/server.js:43,60 passes only args to def.handler, so the file-bridge work (src/bridge/filebridge.ts pending map) is not cancelled [harmonized: the SDK or a 202 receives the cancel, the server never stops the work]
- Server instructions: **yes**: src/index.ts:11-27 INSTRUCTIONS, passed at src/index.ts:76-80 and set by mcp-core dist/server.js:35
- Resources: **no**: Only registerTool is used (mcp-core dist/server.js:37); no resources
- Resource templates or subscriptions: **no**: No resources
- Prompts: **no**: No prompts registered
- Completions: **no**: No completions
- List change notifications: **no**: All tools registered before server.connect (src/index.ts:60-62,81); no list_changed emitted at runtime. SDK mcp.js:64 declares tools.listChanged automatically but the list never changes
- Protocol tests in CI: **no**: ci.yml:28-35 runs pnpm build/typecheck/test; test/ files cover tools, schemas, patch, filebridge, Lua/TS contract (test/contract.test.ts) but none exercises MCP protocol or conformance

### TomDotBat/gmcl_mcp

Commit `1407d6199115`, SDK: @modelcontextprotocol/sdk 1.29.0.

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): server/src/index.ts:9,18 McpServer from @modelcontextprotocol/sdk, locked 1.29.0 (server/package-lock.json:37-38); SDK 1.29.0 dist/esm/types.js:2 LATEST_PROTOCOL_VERSION='2025-11-25'
- Version negotiation: **yes** (unknown -> 2025-11-25): SDK 1.29.0 dist/esm/server/index.js:274 (unsupported requested version -> LATEST_PROTOCOL_VERSION); server/src/index.ts:18
- Structured results: **no**: server/src/index.ts: registerTool calls (l.101-365) give description/inputSchema only; no outputSchema, results are textResult (l.21-23) without structuredContent
- Tool errors as results: **yes**: server/src/index.ts:26-28 errorResult sets isError:true; l.40-42 call() maps failed IPC envelopes to it; SDK also converts thrown handler errors to isError results
- Tool annotations: **no**: No annotations passed in any registerTool config (server/src/index.ts:101-365)
- Tool titles: **no**: No title in any registerTool config (server/src/index.ts:101-365)
- Tasks: **no**: No tasks capability or handlers; McpServer built with no options (server/src/index.ts:18)
- Progress: **no**: No progress notifications; handlers do not take the SDK extra argument (e.g. server/src/index.ts:111,120)
- Cancellation stops the work: **no**: SDK 1.29.0 shared/protocol.js:27 handles notifications/cancelled and aborts the signal, but no handler reads it (no signal/abort in server/src/*.ts), so the in-game IPC call (ipc.request, server/src/ipc.ts) keeps running [harmonized: the SDK or a 202 receives the cancel, the server never stops the work]
- Server instructions: **no**: server/src/index.ts:18 McpServer constructed with only name/version; no instructions
- Resources: **no**: Only registerTool used; no resources
- Resource templates or subscriptions: **no**: No resources
- Prompts: **no**: No prompts
- Completions: **no**: No completions
- List change notifications: **no**: Static tool set registered before connect (server/src/index.ts:101-383); no list_changed emission. SDK mcp.js:64 declares tools.listChanged but it is never exercised
- Protocol tests in CI: **no**: /.github/workflows/build.yml:69-70 only npm ci and npm run build; no tests in server/package.json scripts

### Pollux12/vscode-gmod-glua-ls

Commit `20c00690081f`, SDK: none (hand-written Streamable HTTP server in src/mcp/mcpHttpServer.ts).

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): src/mcp/mcpHttpServer.ts:13 MCP_PROTOCOL_VERSIONS[0]; l.124-129, l.304 initialize reply (hand-written JSON-RPC, no SDK)
- Version negotiation: **yes** (unknown -> 2025-11-25): src/mcp/mcpHttpServer.ts:124-129 negotiateProtocolVersion returns the client's version if supported, else the newest; test src/test/suite/mcpHttpServer.test.ts:84
- Structured results: **no**: tool definitions (McpToolDefinition, src/mcp/mcpHttpServer.ts:35-41) have no outputSchema; McpToolResult (l.22-25) has no structuredContent
- Tool errors as results: **yes**: src/mcp/mcpHttpServer.ts:119-121 textResult(..., isError); l.331-335 a throwing tool becomes a result with isError:true; src/mcp/tools.ts:45,68 ToolInputError -> isError; test mcpHttpServer.test.ts:131. (Unknown tool name is a JSON-RPC error, l.325, as the spec allows.)
- Tool annotations: **yes** (7 of 7 tools): annotations with readOnlyHint/destructiveHint/idempotentHint/openWorldHint on every tool: src/mcp/runtimeTools.ts:335,478,809; src/mcp/logTools.ts:83,190; src/mcp/codeTools.ts:172,456
- Tool titles: **yes** (7 of 7 tools): title on every tool: src/mcp/runtimeTools.ts:317,459,773; src/mcp/logTools.ts:65,173; src/mcp/codeTools.ts:157,440 (human sentences, not the identifier)
- Tasks: **no**: src/mcp/mcpHttpServer.ts:305 capabilities = {tools} only; dispatch (l.298-318) has no tasks/* methods
- Progress: **no**: No notifications/progress emitted (responses are single JSON bodies, src/mcp/mcpHttpServer.ts:274-278; no progressToken use in src/mcp/*)
- Cancellation stops the work: **no**: notifications/* are acknowledged with 202 and ignored (src/mcp/mcpHttpServer.ts:291-294), so notifications/cancelled is not handled. Waits do abort when the HTTP connection closes (src/mcp/mcpHttpServer.ts:258,382-390; src/mcp/logTools.ts:107-108, runtimeTools.ts:407-408,520), a transport-level hang-up the spec says should not be read as cancellation.
- Server instructions: **yes**: src/mcp/mcpHttpServer.ts:307 instructions in initialize result; text src/mcp/tools.ts:8-27
- Resources: **no**: src/mcp/mcpHttpServer.ts:312-317 dispatch has no resources/* methods; capabilities l.305 tools only
- Resource templates or subscriptions: **no**: No resources
- Prompts: **no**: src/mcp/mcpHttpServer.ts:312-317 no prompts/* methods
- Completions: **no**: src/mcp/mcpHttpServer.ts:312-317 no completion/complete
- List change notifications: **no**: src/mcp/mcpHttpServer.ts:305 declares tools.listChanged:false and never sends notifications (server has no outbound channel: POST-only, no GET stream)
- Protocol tests in CI: **partial**: .github/workflows/tests.yml:48 runs extension-host tests including src/test/suite/mcpHttpServer.test.ts (initialize, batches, errors, hosts) and mcpInstructions.test.ts; no official conformance suite

### Celant/GmodMCP

Commit `ba6a5963954f`, SDK: none (hand-written in Lua, module/lua/gmodmcp/core/mcp.lua, over a C++ HTTP listener).

- Protocol 2025-06-18 or newer: **no** (2024-11-05): module/lua/gmodmcp/core/mcp.lua:4 PROTOCOL_VERSION = "2024-11-05"; returned at l.53 initialize
- Version negotiation: **yes** (always answers 2024-11-05 (its only version)): module/lua/gmodmcp/core/mcp.lua:53 initialize ignores the requested version and replies with its single supported version
- Structured results: **no**: module/lua/gmodmcp/core/tools.lua:3-10 tool list exposes only name/description/inputSchema; results are content only (module/lua/gmodmcp/core/mcp.lua:75)
- Tool errors as results: **yes**: module/lua/gmodmcp/core/mcp.lua:68-73 done(errStr) answers {content=[text], isError=true}; l.79 pcall failures too. Unknown tool is a JSON-RPC error (l.64).
- Tool annotations: **no**: module/lua/gmodmcp/core/tools.lua:7 tools/list copies name, description, inputSchema only
- Tool titles: **no**: module/lua/gmodmcp/core/tools.lua:7 no title field
- Tasks: **no**: module/lua/gmodmcp/core/mcp.lua:55 capabilities = {tools = {}}; no tasks/* methods
- Progress: **no**: module/lua/gmodmcp/core/mcp.lua:52-82 no notifications/progress; no progressToken handling
- Cancellation stops the work: **no**: module/lua/gmodmcp/core/mcp.lua:52-82 no notifications/cancelled handler (falls to 'Unknown method' error l.81); nothing stops running tools
- Server instructions: **no**: module/lua/gmodmcp/core/mcp.lua:53-55 initialize result has protocolVersion, serverInfo, capabilities only; no instructions
- Resources: **no**: module/lua/gmodmcp/core/mcp.lua:52-82 no resources/* methods
- Resource templates or subscriptions: **no**: No resources
- Prompts: **no**: module/lua/gmodmcp/core/mcp.lua:52-82 no prompts/* methods
- Completions: **no**: module/lua/gmodmcp/core/mcp.lua:52-82 no completion/complete
- List change notifications: **no**: module/lua/gmodmcp/core/mcp.lua:55 capabilities.tools = {} (no listChanged); HTTP request/response only, no notification channel
- Protocol tests in CI: **partial**: .github/workflows/build.yml:12-24 runs luajit module/tests/lua/run.lua including module/tests/lua/mcp_spec.lua (protocol unit tests); no official conformance suite

### Earu/GTerm

Commit `aa6453425ac3`, SDK: none (hand-written Streamable HTTP server over System.Net.HttpListener, MCP/MCPServer.cs).

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): MCP/MCPServer.cs:16-22 SupportedProtocolVersions[0]='2025-11-25'; l.265-290 HandleInitialize (hand-written, System HttpListener, no SDK)
- Version negotiation: **yes** (unknown -> 2025-11-25): MCP/MCPServer.cs:267-270 echoes a supported client version, else answers SupportedProtocolVersions[0]
- Structured results: **no**: MCP/MCPServer.cs:484-900 tools/list entries have name/description/inputSchema/annotations only; results are content only (l.296-310)
- Tool errors as results: **yes**: MCP/MCPServer.cs:302-306 Err() returns isError=true (used 49 times in MCP/MCPServer.cs); only unknown tool/method and unexpected exceptions become JSON-RPC errors (l.247,255,949)
- Tool annotations: **yes** (15 of 15 tools): MCP/MCPServer.cs:507,536,571,601,631,650,674,698,738,789,818,842,853,864,898 annotations with readOnlyHint/destructiveHint/idempotentHint/openWorldHint on each of the 15 tools
- Tool titles: **no**: MCP/MCPServer.cs:484-900 no title field on any tool (grep title in MCP/ finds only ConsentPrompt UI titles)
- Tasks: **no**: MCP/MCPServer.cs:280-283 capabilities = {tools} only; method switch (l.241-248) has no tasks/*
- Progress: **no**: MCP/MCPServer.cs:241-248 no notifications/progress; single JSON reply per POST (HandlePostRequest l.223-263)
- Cancellation stops the work: **no**: MCP/MCPServer.cs:225-236 every notification, including notifications/cancelled, is acknowledged with 202 and dropped; HandleToolCall (l.903-949) receives no token. CancellationToken only used by StartAsync (l.77) and the console collector
- Server instructions: **yes**: MCP/MCPServer.cs:29-70 Instructions text; l.284 instructions in initialize result
- Resources: **no**: MCP/MCPServer.cs:241-248 no resources/* methods; capabilities l.280-283 tools only
- Resource templates or subscriptions: **no**: No resources
- Prompts: **no**: MCP/MCPServer.cs:241-248 no prompts/* methods
- Completions: **no**: MCP/MCPServer.cs:241-248 no completion/complete
- List change notifications: **no**: MCP/MCPServer.cs:280-283 capabilities.tools = {} with no listChanged; POST-only transport (GET 405) has no outbound channel. The tool-package consent feature (MCP/ToolPackages.cs) adds capabilities via the call_package_tool tool instead of changing the list
- Protocol tests in CI: **no**: .github/workflows/build.yml only restores/publishes/builds the C# app and the native module; no tests

### mathis1M/gmod-mcp

Commit `487f8d235ab3`, SDK: @modelcontextprotocol/sdk 1.30.0.

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): mcp/server.ts:6,156-162 McpServer from @modelcontextprotocol/sdk, locked 1.30.0 (mcp/bun.lock:41); SDK 1.30.0 types.js:2 LATEST_PROTOCOL_VERSION='2025-11-25'
- Version negotiation: **yes** (unknown -> 2025-11-25): SDK 1.30.0 dist/esm/server/index.js:263 (unsupported requested version -> LATEST_PROTOCOL_VERSION); mcp/server.ts:156
- Structured results: **no**: mcp/server.ts:127-129 json() returns a text block of JSON only; registerTool configs (l.164-353) have no outputSchema
- Tool errors as results: **no**: mcp/server.ts:127-129,137-152,198-201,249-252,307-310,334-337,342: failures are returned as json({ok:false,message}) without isError; the helper json() never sets isError
- Tool annotations: **no**: mcp/server.ts:164-353 no annotations on any registerTool call
- Tool titles: **no**: mcp/server.ts:164-353 no title on any tool
- Tasks: **no**: mcp/server.ts:156-162 McpServer built with instructions only; no tasks
- Progress: **no**: mcp/server.ts:167,192,240,288,332 handlers ignore the SDK extra argument; no progress notifications (exec_lua_code waits up to 11 s, l.13,299)
- Cancellation stops the work: **no**: SDK 1.30.0 shared/protocol.js:27 handles notifications/cancelled and aborts the request signal, but no handler reads it (mcp/server.ts:167-352); the TCP bridge exchange (l.25-53) keeps running until its own timeout and the Lua keeps executing [harmonized: the SDK or a 202 receives the cancel, the server never stops the work]
- Server instructions: **yes**: mcp/server.ts:159-160 instructions passed to McpServer
- Resources: **no**: mcp/server.ts:164-353 only registerTool; no resources
- Resource templates or subscriptions: **no**: No resources
- Prompts: **no**: No prompts registered
- Completions: **no**: No completions
- List change notifications: **no**: mcp/server.ts:164-353 static tool set registered before connect; no list_changed emission (SDK mcp.js:64 declares the capability but it is never exercised)
- Protocol tests in CI: **no**: mcp/server.test.ts:1-39 tests only the validateExec helper (bun test); .github/workflows/publish.yml runs no test step and no protocol or conformance test

### unknown-gd/gm_mcp

Commit `900947618be2`, SDK: @modelcontextprotocol/sdk 1.32.2 (mcp/bun.lock:20).

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): mcp/server.ts:131 (McpServer, SDK 1.32.2 server/index.js _oninitialize; types.js:2 LATEST_PROTOCOL_VERSION=2025-11-25)
- Version negotiation: **yes**: SDK 1.32.2 server/index.js:263 returns LATEST when requested version unsupported; server created at mcp/server.ts:131
- Structured results: **no**: tools registered with description/inputSchema only (mcp/server.ts:139-302); no outputSchema, no structuredContent; results are JSON.stringify text (server.ts:96-98)
- Tool errors as results: **no**: every failure is a normal result with {ok:false,message} text (mcp/server.ts:114,164,208,267,284,299); isError is never set (no occurrence in the file)
- Tool annotations: **no**: no annotations on any of the 5 tools (mcp/server.ts:139-302)
- Tool titles: **no**: no title on any tool (mcp/server.ts:139-302)
- Tasks: **no**: no tasks capability; McpServer created with only instructions (mcp/server.ts:131-137)
- Progress: **no**: handlers take only args, no extra/_meta.progressToken use (mcp/server.ts:142,159,198,238,282)
- Cancellation stops the work: **no**: handlers ignore extra.signal (mcp/server.ts:142-302); SDK aborts the signal on notifications/cancelled but the bridge socket request keeps running to its 1s/11s timeout (server.ts:10-11,20-43)
- Server instructions: **yes**: mcp/server.ts:134-135 instructions: 'MCP for Garry's Mod. For Lua execution, avoid hook Think...'
- Resources: **no**: no registerResource; capabilities only tools (mcp/server.ts:131-305)
- Resource templates or subscriptions: **no**: no resources at all
- Prompts: **no**: no registerPrompt
- Completions: **no**: no completions capability, no completable args
- List change notifications: **no**: tool list is static, registered before connect (mcp/server.ts:139-302); no sendToolListChanged
- Protocol tests in CI: **no**: CI job runs 'bun test' (.github/workflows/build.yml:95-117) but the only test, mcp/server.test.ts:1-39, checks the validateExec helper, no MCP protocol test

### BrownJourney/gmod-mcp

Commit `cfc2c34f8ff6`, SDK: @modelcontextprotocol/sdk 1.29.0 (server/package-lock.json:486).

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): server/src/index.ts:79 McpServer, SDK 1.29.0 types.js:2 LATEST_PROTOCOL_VERSION=2025-11-25
- Version negotiation: **yes**: SDK 1.29.0 server/index.js:274 falls back to LATEST for an unsupported requested version; server/src/index.ts:79
- Structured results: **no**: no outputSchema, no structuredContent; reply() returns text only (server/src/index.ts:40-48)
- Tool errors as results: **partial**: transport/bridge failures return isError:true (server/src/index.ts:40-47,50-54,257-260); but a Lua error is deliberately a normal result without isError (index.ts:57-59,70-72, description at 119-122)
- Tool annotations: **no**: no annotations on the 6 tools (server/src/index.ts:81-300)
- Tool titles: **yes**: title on all 6 tools: server/src/index.ts:84,117,141,162,208,240
- Tasks: **no**: no tasks capability
- Progress: **no**: no progressToken use; handlers take only args (server/src/index.ts:98,131-137)
- Cancellation stops the work: **no**: no use of extra.signal; bridge.request runs to its own timeout_ms (server/src/index.ts:122-136, bridge.ts)
- Server instructions: **no**: McpServer created with serverInfo only, no instructions (server/src/index.ts:79)
- Resources: **no**: no registerResource
- Resource templates or subscriptions: **no**: no resources
- Prompts: **no**: no registerPrompt
- Completions: **no**: no completions
- List change notifications: **no**: static tool list registered before connect (server/src/index.ts:81-305)
- Protocol tests in CI: **no**: no CI workflow in the repo (no .github); server/test/index.smoke.test.ts:1-90 drives the stdio server with the SDK Client (listTools, callTool) but only runs locally via 'vitest run' (server/package.json:8)

### DBOYttt/gmod-mcp

Commit `1d0415761495`, SDK: mcp (Python SDK, FastMCP), unpinned 'mcp[cli]>=1.0' (pyproject.toml:11), no lockfile; graded against 1.27.1, the latest 1.x at the commit date 2026-05-27.

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): gr_mcp/server.py:5,30 FastMCP; Python SDK 1.27.1 types.py:27 LATEST_PROTOCOL_VERSION=2025-11-25
- Version negotiation: **yes**: SDK 1.27.1 server/session.py:173-175 answers LATEST for an unsupported version; gr_mcp/server.py:30
- Structured results: **no**: all 16 tools are annotated '-> dict' (gr_mcp/server.py:34-195); SDK 1.27.1 fastmcp/utilities/func_metadata.py:378-405 gives a bare dict no output model, so no outputSchema/structuredContent
- Tool errors as results: **no**: failures are returned as {'ok':False,'error':...} dicts (gr_mcp/client_manager.py:174,181,222,252; pty_manager.py:137,142; lua_runner.py:25); no tool raises (no 'raise' in server.py), so isError is never set
- Tool annotations: **no**: @mcp.tool() called with no annotations on every tool (gr_mcp/server.py:33-195)
- Tool titles: **no**: @mcp.tool() with no title argument (gr_mcp/server.py:33-195)
- Tasks: **no**: no tasks
- Progress: **no**: no tool takes a Context; no report_progress (gr_mcp/server.py)
- Cancellation stops the work: **no**: no cancellation wiring; tools use asyncio.to_thread / PTY waits that are not tied to the request (gr_mcp/server.py:80-100,142-150)
- Server instructions: **no**: FastMCP('gmod') with no instructions (gr_mcp/server.py:30)
- Resources: **no**: no @mcp.resource
- Resource templates or subscriptions: **no**: no resources or templates
- Prompts: **no**: no @mcp.prompt
- Completions: **no**: no completion handler
- List change notifications: **no**: static tool list
- Protocol tests in CI: **no**: no CI workflow in the repo; tests/ (pytest) cover file_watcher, lua_runner, pty_manager, client_manager, input_controller, screenshot, none of them MCP protocol

### Shaar-games/gmod_mcp

Commit `d04c71bbd27e`, SDK: github.com/modelcontextprotocol/go-sdk v1.4.0 (go.mod:6).

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): main.go:291 mcp.NewServer (go-sdk v1.4.0); SDK mcp/shared.go:44-49 supportedProtocolVersions includes 2025-11-25 (default/latest constant is 2025-06-18, shared.go:37)
- Version negotiation: **yes**: SDK v1.4.0 mcp/shared.go:53-63 negotiatedVersion returns latest for an unsupported client version; server main.go:291
- Structured results: **yes**: all 7 tools use mcp.AddTool with a typed output struct (main.go:305-340, game_events.go:32,67, experiment.go:148); SDK v1.4.0 mcp/server.go:307-381 derives outputSchema and fills StructuredContent
- Tool errors as results: **partial**: IsError set on failures: main.go:74,173; game_events.go:36,40; experiment.go:152,156,160; but handleGetConsoleOutput returns nil result with Success:false (main.go:257,266) and LaunchGame similar (main.go:122,131), so those failures are not isError
- Tool annotations: **no**: mcp.Tool literals carry only Name/Description (main.go:305-340)
- Tool titles: **no**: no Title on any mcp.Tool (main.go:305-340, game_events.go:32,67, experiment.go:148)
- Tasks: **no**: no tasks capability
- Progress: **no**: no progress notifications (no NotifyProgress use)
- Cancellation stops the work: **partial**: SDK v1.4.0 mcp/transport.go:195-203 cancels the request context on notifications/cancelled; handlers pass ctx into the waits (internal/gmod/command.go:70,100-104,143; gmod.go:205; experiment.go:86) so waiting/polling stops, but a command already injected into the engine and a Steam launch cannot be undone
- Server instructions: **yes**: main.go:294-298 ServerOptions.Instructions
- Resources: **yes**: game_events.go:74-85 AddResource gmod://events with a read handler returning JSON event history
- Resource templates or subscriptions: **yes**: main.go:297-298 SubscribeHandler/UnsubscribeHandler; game_events.go:55-60 validates URI; game_events.go:109 server.ResourceUpdated; SDK mcp/server.go:589 declares resources.subscribe
- Prompts: **no**: no AddPrompt
- Completions: **no**: no CompletionHandler
- List change notifications: **no**: tools/resources are registered before Run (main.go:300-340); nothing is added or removed later, so no list_changed is sent (SDK declares listChanged:true by default)
- Protocol tests in CI: **no**: no CI workflow in the repo (no .github, build.cmd/release.cmd only); command_tool_test.go and game_events_test.go exercise the server over an in-memory SDK client (subscribe, isError) but are not run by CI

### Avrena/srcds-mcp

Commit `a6933a83a540`, SDK: none (hand-written JSON-RPC stdio loop in srcds_mcp.py, MCP_VERSION 2.3.1).

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): srcds_mcp.py:30-36 MCP_PROTOCOL_VERSION and MCP_SUPPORTED_PROTOCOLS; srcds_mcp.py:5044-5046
- Version negotiation: **yes**: srcds_mcp.py:5044 answers MCP_PROTOCOL_VERSION when the requested version is not in the supported tuple; test_srcds_mcp.py:440-452
- Structured results: **no**: TOOLS entries have name/description/inputSchema only (srcds_mcp.py:4650-5000); results are text (5083-5085)
- Tool errors as results: **yes**: srcds_mcp.py:5070-5075 config error and 5076-5085 tool exception return isError:true with a message; each tool returns (text, is_error) (e.g. 3385-3452)
- Tool annotations: **no**: no annotations key in TOOLS (srcds_mcp.py:4650-5000)
- Tool titles: **no**: no title key in TOOLS
- Tasks: **no**: capabilities is {'tools':{}} (srcds_mcp.py:5047); no tasks methods
- Progress: **no**: no notifications/progress emitted; long tools only write logs
- Cancellation stops the work: **no**: srcds_mcp.py:5052-5053 and 5090 ignore notifications; single-threaded loop, no notifications/cancelled handling
- Server instructions: **yes**: srcds_mcp.py:5049 'instructions': MCP_INSTRUCTIONS (defined at 4620)
- Resources: **no**: capabilities only tools (srcds_mcp.py:5047); no resources/list handler (unknown methods get -32601 at 5092)
- Resource templates or subscriptions: **no**: no resources
- Prompts: **no**: no prompts/list handler
- Completions: **no**: no completion/complete handler
- List change notifications: **no**: tool list is a static module constant (srcds_mcp.py:4650,4991); no list_changed
- Protocol tests in CI: **partial**: .github/workflows/tests.yml:29 runs 'python -m unittest discover' on Linux+Windows, Python 3.8 and 3.13; one protocol test calls handle('initialize') with an unknown version (test_srcds_mcp.py:440-452); no conformance suite

### beekamai/gmod-mcp

Commit `fe83976f4900`, SDK: @modelcontextprotocol/sdk ^0.5.0 (package.json:43), no lockfile; graded against 0.5.0.

- Protocol 2025-06-18 or newer: **no** (2024-11-05): src/index.js:536 Server from SDK 0.5.0; SDK types.js:2-6 LATEST_PROTOCOL_VERSION=2024-11-05, supports only 2024-11-05 and 2024-10-07
- Version negotiation: **yes**: SDK 0.5.0 server/index.js:130-132 answers LATEST (2024-11-05) when the requested version is unsupported; src/index.js:536
- Structured results: **no**: ListTools returns name/description/inputSchema only (src/index.js:548-750); results are text/image content
- Tool errors as results: **yes**: unknown tool and any thrown error return isError:true with a message (src/index.js:789,800,825,1002,1013); failures in the tools throw (e.g. gmod_screenshot 'await captureGModWindow()' at 874-890)
- Tool annotations: **no**: no annotations in the tool list (src/index.js:548-750)
- Tool titles: **no**: no title (spec feature of 2025-06-18; SDK 0.5.0 cannot express it)
- Tasks: **no**: capabilities {tools:{}} (src/index.js:542-544)
- Progress: **no**: no progress notifications
- Cancellation stops the work: **no**: CallTool handler ignores the request signal (src/index.js:755); socket/SSH work continues
- Server instructions: **no**: Server created without instructions (src/index.js:536-546; SDK 0.5.0 InitializeResult has no instructions)
- Resources: **no**: capabilities only tools (src/index.js:542)
- Resource templates or subscriptions: **no**: no resources
- Prompts: **no**: no prompts
- Completions: **no**: no completions
- List change notifications: **no**: static tool list
- Protocol tests in CI: **no**: no CI, no tests in the repo (git ls-files shows none)

### AngelCen14/gmod-mcp

Commit `0a5dafa000ae`, SDK: Spring AI 1.0.3 starter spring-ai-starter-mcp-server-webmvc (gmod-mcp-springboot/pom.xml:31,40) -> MCP Java SDK mcp-spring-webmvc/mcp 0.10.0.

- Protocol 2025-06-18 or newer: **no** (2024-11-05): pom.xml:31,40 Spring AI 1.0.3 -> MCP Java SDK 0.10.0; McpSchema.java:40 LATEST_PROTOCOL_VERSION=2024-11-05, McpAsyncServer.java:109 supports only that
- Version negotiation: **yes**: MCP Java SDK 0.10.0 McpAsyncServer.java:204-218 answers its single supported version when the client asks for another
- Structured results: **no**: one @Tool method returning a record (service/GModService.java:16-18); Spring AI 1.0.3 does not emit outputSchema nor structuredContent
- Tool errors as results: **no**: GmodRconClient.sendCommand turns IOException and auth failure into a normal GmodResponse message (client/GmodRconClient.java:21-29); Spring AI marks isError only on thrown exceptions (spring-ai-mcp McpToolUtils.java:186-187)
- Tool annotations: **no**: @Tool(description=...) only (service/GModService.java:16)
- Tool titles: **no**: no title on @Tool (GModService.java:16)
- Tasks: **no**: no tasks
- Progress: **no**: tool takes no exchange/progress token
- Cancellation stops the work: **no**: no cancellation wiring; blocking RCON call (GmodRconClient.java:22-29)
- Server instructions: **no**: spring.ai.mcp.server.instructions not set (src/main/resources/application.yaml:7-14)
- Resources: **no**: capability resources is declared by default (McpServerAutoConfiguration.java:215) but no resource specification exists, so resources/list is empty
- Resource templates or subscriptions: **no**: no resources, no templates, subscribe=false (McpServerAutoConfiguration.java:215)
- Prompts: **no**: prompts capability declared by default (McpServerAutoConfiguration.java:227) but no prompts registered
- Completions: **no**: completions capability is declared by default (McpServerAutoConfiguration.java:239) but no completion specification is registered
- List change notifications: **no**: tools.listChanged:true is declared by default (McpServerAutoConfiguration.java:191, property default true) but the single tool never changes and nothing is emitted
- Protocol tests in CI: **no**: no CI; the only test is a @SpringBootTest contextLoads (src/test/java/.../GmodMcpApplicationTests.java:6-12)

### WojciechMichna/GmodMCPServer

Commit `ca58a1cf3236`, SDK: none (hand-written JSON-RPC over tiny_http 0.12, Rust).

- Protocol 2025-06-18 or newer: **no** (2024-11-05): src/lib.rs:134
- Version negotiation: **yes** (2024-11-05 (fixed)): src/lib.rs:129-138 (always answers 2024-11-05 whatever the client sent)
- Structured results: **no**: src/lib.rs:151-173 tools have inputSchema only; results are text content only
- Tool errors as results: **no**: src/lib.rs:192-196 bad arguments give a JSON-RPC -32602 error; unknown tool name falls to -32601 (:126); no isError anywhere
- Tool annotations: **no**: no MCP handler/field for this
- Tool titles: **no**: no MCP handler/field for this
- Tasks: **no**: no MCP handler/field for this
- Progress: **no**: no MCP handler/field for this
- Cancellation stops the work: **no**: no MCP handler/field for this
- Server instructions: **no**: src/lib.rs:133-137 initialize result has no instructions
- Resources: **no**: no MCP handler/field for this
- Resource templates or subscriptions: **no**: no MCP handler/field for this
- Prompts: **no**: no MCP handler/field for this
- Completions: **no**: no MCP handler/field for this
- List change notifications: **no**: no MCP handler/field for this
- Protocol tests in CI: **no**: no .github/workflows, no tests in repo (12 files)

### YeqhCorporation/GmodBridgeServer

Commit `6c854598fa0e`, SDK: none (GABP, not MCP).

- Protocol 2025-06-18 or newer: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Version negotiation: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Structured results: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Tool errors as results: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Tool annotations: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Tool titles: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Tasks: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Progress: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Cancellation stops the work: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Server instructions: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Resources: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Resource templates or subscriptions: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Prompts: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Completions: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- List change notifications: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18
- Protocol tests in CI: **n/a**: not an MCP server: it is the game-side GABP server (framed TCP, session/hello + tools/list + tools/call, crates/gmod-gabp/src/gabp/runtime.rs:130-155); the MCP layer is GABS (external, pardeike/GABS), README.md:10-18

### gaster4432/gmod-mcp-bridge

Commit `a1d9667c95e3`, SDK: none (hand-written JSON-RPC on FastAPI, no mcp package; requirements.txt: fastapi, uvicorn, websockets).

- Protocol 2025-06-18 or newer: **no** (echo of client (default 2024-11-05)): main.py:123,128 echoes the client's version, falls back to 2024-11-05; nothing from 2025-03-26 on is implemented
- Version negotiation: **partial** (echo): main.py:123-128 always echoes the client's protocolVersion
- Structured results: **no**: no MCP handler/field for this
- Tool errors as results: **yes**: main.py:150-156,169-184 offline agent, timeout and tool exception all return result.isError true with text
- Tool annotations: **no**: no MCP handler/field for this
- Tool titles: **no**: no MCP handler/field for this
- Tasks: **no**: no MCP handler/field for this
- Progress: **no**: no MCP handler/field for this
- Cancellation stops the work: **no**: main.py:119-120 notifications/cancelled is acknowledged with 202 and ignored; the queued/running call is not stopped [harmonized: the SDK or a 202 receives the cancel, the server never stops the work]
- Server instructions: **no**: no MCP handler/field for this
- Resources: **no**: no MCP handler/field for this
- Resource templates or subscriptions: **no**: no MCP handler/field for this
- Prompts: **no**: no MCP handler/field for this
- Completions: **no**: no MCP handler/field for this
- List change notifications: **no**: no MCP handler/field for this
- Protocol tests in CI: **no**: no CI, no tests in repo (2 files)

### MarwanDevSpace/mcp-garry-codes

Commit `f52c91e11eaf`, SDK: @modelcontextprotocol/sdk 1.30.1 (package-lock.json:489-490; low-level Server class).

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): src/server.ts:45 new Server(...); SDK 1.30.1 dist/esm/types.js:2 LATEST_PROTOCOL_VERSION
- Version negotiation: **yes**: src/server.ts:45; SDK 1.30.1 dist/esm/server/index.js:263 answers LATEST when the requested version is unsupported
- Structured results: **partial**: src/contracts/tool_definitions.ts:125 etc. 9/9 tools declare outputSchema, but src/server.ts:121-129 returns only content text, no structuredContent (grep finds none in src/)
- Tool errors as results: **yes**: src/server.ts:101-115,128,133-146 isError true for unknown tool, status failed and thrown errors
- Tool annotations: **yes**: src/contracts/tool_definitions.ts:88-94 annotations with readOnlyHint/destructiveHint/idempotentHint/openWorldHint, 9 tools
- Tool titles: **yes**: src/contracts/tool_definitions.ts:85 title on all 9 tools
- Tasks: **no**: not declared in capabilities (src/server.ts:51-55 only tools, resources, prompts) and no handler
- Progress: **no**: not declared in capabilities (src/server.ts:51-55 only tools, resources, prompts) and no handler
- Cancellation stops the work: **no**: not declared in capabilities (src/server.ts:51-55 only tools, resources, prompts) and no handler
- Server instructions: **no**: not declared in capabilities (src/server.ts:51-55 only tools, resources, prompts) and no handler
- Resources: **yes**: src/server.ts:151-204 resources/list (4 gmod:// resources) and resources/read with content
- Resource templates or subscriptions: **no**: not declared in capabilities (src/server.ts:51-55 only tools, resources, prompts) and no handler
- Prompts: **yes**: src/server.ts:207-283 prompts/list (9 prompts) and prompts/get
- Completions: **no**: not declared in capabilities (src/server.ts:51-55 only tools, resources, prompts) and no handler
- List change notifications: **no**: not declared in capabilities (src/server.ts:51-55 only tools, resources, prompts) and no handler
- Protocol tests in CI: **partial**: test/contract/tools_contract.test.ts:10-20 checks the tools/list handler (vitest, npm test)

### moonexpr/jaycemod

Commit `60e1b00e6046`, SDK: none (hand-written stdio JSON-RPC, Python stdlib; docstring :18-22; the server is .devtools/bin/gmod_mcp.py in a Source mod repo).

- Protocol 2025-06-18 or newer: **yes** (echo of client (default 2025-06-18)): .devtools/bin/gmod_mcp.py:280; test_gmod_mcp.py:58-62
- Version negotiation: **partial**: .devtools/bin/gmod_mcp.py:280 params.get('protocolVersion', '2025-06-18') echoed back
- Structured results: **no**: no MCP handler/field for this
- Tool errors as results: **partial**: .devtools/bin/gmod_mcp.py:272-273 ToolError/OpFailed/BridgeDown/NoReply give isError true (also unknown tool :269-270)
- Tool annotations: **no**: no MCP handler/field for this
- Tool titles: **no**: no MCP handler/field for this
- Tasks: **no**: no MCP handler/field for this
- Progress: **no**: no MCP handler/field for this
- Cancellation stops the work: **no**: no MCP handler/field for this
- Server instructions: **no**: no MCP handler/field for this
- Resources: **no**: no MCP handler/field for this
- Resource templates or subscriptions: **no**: no MCP handler/field for this
- Prompts: **no**: no MCP handler/field for this
- Completions: **no**: no MCP handler/field for this
- List change notifications: **no**: no MCP handler/field for this
- Protocol tests in CI: **partial**: test_gmod_mcp.py:58-72 unit tests of initialize, notification and unknown-method handling

### Misakiwww/gmod-vibe-coding

Commit `3491197cd285`, SDK: none for the graded server (profiles/gmod/tools/mcp_ssh: hand-written stdio JSON-RPC, paramiko).

- Protocol 2025-06-18 or newer: **partial** (2025-03-26): profiles/gmod/tools/mcp_ssh/mcpserver.py:29,107
- Version negotiation: **yes** (2025-03-26 (fixed)): profiles/gmod/tools/mcp_ssh/mcpserver.py:98-112 always answers its fixed version, ignoring the client's
- Structured results: **no**: no MCP handler/field for this
- Tool errors as results: **no**: profiles/gmod/tools/mcp_ssh/tools.py:404,408 failures raise ValueError, which profiles/gmod/tools/mcp_ssh/mcpserver.py:73-80 turns into a JSON-RPC -32603 error; isError is never set
- Tool annotations: **no**: no MCP handler/field for this
- Tool titles: **no**: no MCP handler/field for this
- Tasks: **no**: no MCP handler/field for this
- Progress: **no**: no MCP handler/field for this
- Cancellation stops the work: **no**: no MCP handler/field for this
- Server instructions: **no**: no MCP handler/field for this
- Resources: **no**: no MCP handler/field for this
- Resource templates or subscriptions: **no**: no MCP handler/field for this
- Prompts: **no**: no MCP handler/field for this
- Completions: **no**: no MCP handler/field for this
- List change notifications: **no**: no MCP handler/field for this
- Protocol tests in CI: **partial**: profiles/gmod/tools/mcp_ssh/tests/test_protocol.py:97-132,334-355 protocol-level unit tests (initialize, tools/list, unknown tool)

### TiagoMoscoso/Gmod-Mcp

Commit `c31ec9905c6e`, SDK: mcp (Python SDK) >=1.29,<2, FastMCP (companion/pyproject.toml:12; no lockfile, graded against v1.29.0 source).

- Protocol 2025-06-18 or newer: **yes** (2025-11-25): companion/src/ai_players_companion/mcp/server.py:50 FastMCP(...); SDK v1.29.0 src/mcp/types.py:27 LATEST_PROTOCOL_VERSION
- Version negotiation: **yes**: companion/src/ai_players_companion/mcp/server.py:50; SDK v1.29.0 src/mcp/server/session.py:185-187 answers LATEST when unsupported
- Structured results: **yes**: companion/src/ai_players_companion/mcp/tools.py:31,36,44,57 tools return dict[str, Any]; FastMCP derives outputSchema and returns structuredContent (SDK v1.29.0 fastmcp/utilities/func_metadata.py:363-368)
- Tool errors as results: **yes**: companion/src/ai_players_companion/mcp/tools.py:36-41 unknown_agent raised in a tool; SDK lowlevel/server.py:473-478 turns it into isError true; tests/companion/test_get_agent_tools.py:70 asserts isError
- Tool annotations: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- Tool titles: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- Tasks: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- Progress: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- Cancellation stops the work: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- Server instructions: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- Resources: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- Resource templates or subscriptions: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- Prompts: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- Completions: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- List change notifications: **no**: not wired by the server author (FastMCP(...) at mcp/server.py:50-56 passes no instructions, tool annotations/titles, tasks, prompts, resources or completions)
- Protocol tests in CI: **partial**: tests/companion/test_mcp_host_spike.py:26-28 and test_get_agent_tools.py:39-70 run in-memory MCP client sessions against the server
