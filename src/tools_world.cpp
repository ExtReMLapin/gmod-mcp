// Tools: world (entities, players, bots, traces), rendering (screenshots, debug draw), sound, performance.
#include <chrono>
#include <cmath>

#include "agent.h"
#include "console.h"
#include "enginejpeg.h"
#include "imagecap.h"
#include "jobs.h"
#include "mcp.h"
#include "platform/platform.h"
#include "realms.h"
#include "reqctx.h"
#include "tasks.h"
#include "tools.h"
#include "util.h"

namespace tools {

using Clock = std::chrono::steady_clock;

static json vec_schema(const std::string &desc) {
    return json{{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}, {"description", desc}};
}
// Shared wording: realms of the world tools. A map must be loaded (the server and client realms exist only then).
static const char *VEC = "[x, y, z] in Hammer units";
static const char *kNeedsMap = " Needs a loaded map (map_load): the server and client realms do not exist at the main menu.";

static json pass(const json &a, std::initializer_list<const char *> keys) {
    json p = json::object();
    for (const char *k : keys)
        if (a.contains(k)) p[k] = a[k];
    return p;
}

// Screenshot: request in a render hook, then poll until the frame has been captured. One attempt, at the format asked for.
static json capture_once(int realm, const json &req) {
    json r = agent::rt(realm, "capture_request", req, 5.0);
    if (!r.value("ok", false)) return r;
    auto t0 = Clock::now();
    for (;;) {
        plat::sleep_ms(15);
        json p = agent::rt(realm, "capture_poll", json::object(), 5.0);
        if (!p.value("ok", false)) return p;
        if (p["result"].value("done", false)) {
            json res = p["result"];
            std::string fmt = res.value("format", "jpeg");
            json out = json{{"ok", true}, {"result", res}};
            out["image"] = json{{"data", p.value("blob_b64", "")}, {"mimeType", fmt == "png" ? "image/png" : "image/jpeg"}};
            out["result"].erase("done");
            return out;
        }
        if (std::chrono::duration<double>(Clock::now() - t0).count() > 10.0)
            return agent::err("timeout", "the frame was not rendered within 10 s (game minimized or frozen?)");
    }
}

// The capture the tools use. Issue #17: an image over imagecap::kMaxBase64 is never returned (the client drops the whole connection
// above 16 MB per message): a PNG that is too big is taken again as a JPEG, at lower qualities, or the call fails with
// result_too_large. Issue #11 (item 8): `scale` enlarges the (cropped) picture here, from a lossless PNG.
static json capture(int realm, const json &req) {
    if (req.value("compact", false)) {
        // Issue #40: no size option given: the window is captured losslessly, shrunk to at most 960 px wide and sent as a JPEG
        // at a moderate quality (the format and quality the caller named are kept). `full: true` skips this.
        json r = req;
        r.erase("compact");
        r.erase("quality");
        r["format"] = "png";
        return imagecap::apply_compact(capture_once(realm, r), req.value("format", "jpeg"), req.value("quality", imagecap::kCompactQuality));
    }
    if (req.contains("scale")) {
        json r = req;
        r.erase("scale");
        r.erase("scale_filter");
        r.erase("quality");
        r["format"] = "png";
        return imagecap::apply_scale(capture_once(realm, r), req["scale"].get<double>(), req.value("scale_filter", "nearest") == "smooth");
    }
    return imagecap::capture_capped(req.value("format", "jpeg"), req.value("quality", 90), [&](const imagecap::Step &step) {
        json r = req;
        r["format"] = step.format;
        r["quality"] = step.quality;
        return capture_once(realm, r);
    });
}

// Screenshot without a client realm (main menu, a VGUI2 dialog, a loading screen): the engine's own `jpeg` command (sent through the
// menu state, like a console command blocked from Lua), then the file it names in its console line is read and deleted
// (src/enginejpeg.cpp). The engine writes it at the backbuffer's size, which is the space ui_click's coordinates are read on. It
// needs neither the client realm nor the render hook, and it works while other windows cover the game.
static std::function<std::string(std::string &)> g_test_sender;
void set_engine_jpeg_sender_for_tests(std::function<std::string(std::string &code)> fn) { g_test_sender = std::move(fn); }

static json engine_jpeg_shot(const json &a) {
    enginejpeg::Io io;
    io.game_dir = agent::config().game_dir;
    io.timeout_s = 4.0;
    io.poll_ms = 15;
    io.cursor_now = [] { return console::cursor_now(); };
    io.read_lines = [](uint64_t &cursor) {
        std::string err;
        console::ReadResult r = console::read(cursor, 500, "", err);
        std::vector<std::string> out;
        for (const auto &l : r.lines) out.push_back(l.text);
        cursor = r.next_cursor;
        return out;
    };
    io.send = [](std::string &code) -> std::string {
        json r = agent::rt(realms::MENU, "engine_cmd", json{{"cmd", "jpeg"}}, 3.0);
        if (r.value("ok", false)) return "";
        code = r.contains("error") ? r["error"].value("code", "capture_failed") : "capture_failed";
        return r.contains("error") ? r["error"].value("message", "the jpeg command was not sent") : "the jpeg command was not sent";
    };
    if (g_test_sender) io.send = g_test_sender;
    io.sleep_ms = [](int ms) { plat::sleep_ms(ms); };
    io.cancelled = [] { return reqctx::cancelled(); };
    enginejpeg::Capture c = enginejpeg::capture(io);
    if (!c.ok) {
        json details = json::object();
        if (!c.file.empty()) details["file"] = c.file;
        return agent::err(c.code, c.message, details.empty() ? json() : details);
    }
    json res = {{"format", "jpeg"}, {"w", c.w}, {"h", c.h}, {"screen_w", c.w}, {"screen_h", c.h}, {"method", "engine_jpeg"},
                {"bytes", c.data.size()}, {"file", c.file}, {"file_deleted", c.deleted}, {"capture_ms", std::round(c.capture_ms)}};
    // The engine's picture is returned as it is: its size, format and quality are its own.
    json ignored = json::array();
    if (a.value("format", "jpeg") != "jpeg") ignored.push_back("format");
    if (a.contains("w")) ignored.push_back("w");
    if (a.contains("h")) ignored.push_back("h");
    if (a.contains("quality")) ignored.push_back("quality");
    for (const char *k : {"crop", "scale", "scale_filter"})
        if (a.contains(k)) ignored.push_back(k);
    if (!ignored.empty()) {
        res["ignored"] = ignored;
        res["note"] = "source engine_jpeg returns the engine's own JPEG at the game's screen size; these arguments were not applied";
    }
    if (!c.warning.empty()) res["warning"] = c.warning;
    json out = {{"ok", true}, {"result", res}};
    out["image"] = json{{"data", util::base64_encode(c.data)}, {"mimeType", "image/jpeg"}};
    if (imagecap::wants_compact(a)) return imagecap::apply_compact_jpeg(std::move(out), imagecap::kCompactQuality);  // Issue #40
    return out;
}

json take_screenshot(const json &a) {
    enginejpeg::SourceFacts f;
    f.requested = a.value("source", "auto");
    f.client_mode = agent::config().mode == agent::Mode::Client;
    f.client_realm_present = agent::realm_present(realms::CLIENT);
    f.client_allowed = agent::lock_status().value("client_allowed", false);
    enginejpeg::SourceChoice c = enginejpeg::choose_source(f);
    if (!c.code.empty()) return agent::err(c.code, c.message);
    json req = pass(a, {"w", "h", "format", "quality", "crop", "scale", "scale_filter"});
    if (imagecap::wants_compact(a)) req["compact"] = true;
    json r = c.source == enginejpeg::Source::Render ? capture(realms::CLIENT, req) : engine_jpeg_shot(a);
    if (r.value("ok", false)) r["result"]["source"] = enginejpeg::source_name(c.source);
    return r;
}

// Fewer turns: `wait_frames` (1..120) frames of the main loop before the capture, so that lua_exec -> screenshot {wait_frames: 2}
// replaces lua_exec -> wait_frames -> screenshot. Reuses the wait_frames tool; null when there is nothing to wait for or it ran,
// else its error (timeout, cancelled).
static json wait_before_capture(const json &a) {
    if (!a.contains("wait_frames") || !a["wait_frames"].is_number_integer()) return nullptr;
    int n = a["wait_frames"].get<int>();
    if (n < 1) return nullptr;
    json w = wait_frames_tool(json{{"n", n}, {"timeout_s", 10.0 + n * 0.5}});
    return w.value("ok", false) ? json(nullptr) : w;
}

static json screenshot_tool(const json &a) {
    json waited = wait_before_capture(a);
    if (!waited.is_null()) return waited;
    return take_screenshot(a);
}

// A tool that draws or renders needs the client realm and the renderer: a dedicated server has neither, whatever the map. The answer
// comes first and gives nothing to chase (no map_load: a map never gives a srcds a client realm).
static json srcds_refusal(const char *tool) {
    if (agent::config().mode == agent::Mode::Client) return nullptr;
    return agent::err("unsupported", std::string(tool) + " needs the client realm and the renderer: a dedicated server (srcds) has neither");
}

static json screenshot_from_tool(const json &a) {
    json refused = srcds_refusal("screenshot_from");
    if (!refused.is_null()) return refused;
    json waited = wait_before_capture(a);
    if (!waited.is_null()) return waited;
    if (!agent::realm_present(realms::CLIENT)) return agent::err("realm_unavailable", "screenshot_from needs a loaded map (client realm)");
    bool custom_size = a.contains("w") || a.contains("h");
    if (custom_size) {
        // Custom size: render the requested view into a render target (no CalcView needed).
        json req = pass(a, {"w", "h", "format", "quality", "fov"});
        req["origin"] = a["pos"];
        req["angles"] = a["ang"];
        return capture(realms::CLIENT, req);
    }
    // Screen size: temporary CalcView hook, wait a few frames, capture, then always remove the hook.
    json s = agent::rt(realms::CLIENT, "view_set", pass(a, {"pos", "ang", "fov"}));
    if (!s.value("ok", false)) return s;
    json req = pass(a, {"format", "quality"});
    req["wait_frames"] = 3;
    if (imagecap::wants_compact(a)) req["compact"] = true;  // Issue #40: the window's size is the default; full: true keeps it
    json r = capture(realms::CLIENT, req);
    json c = agent::rt(realms::CLIENT, "view_clear", json::object());
    if (r.value("ok", false)) {
        r["result"]["method"] = "calcview";
        r["result"]["camera_restored"] = c.value("ok", false) && c["result"].value("removed", false);
    }
    return r;
}

static json sound_trace_tool(const json &a) {
    int r = realm_of(a, "realm", realms::SERVER);
    if (r < 0) return agent::err("invalid_params", "unknown realm");
    int max = a.value("max_calls", 100);
    return trace_hook(r, "sound_trace_start", json{{"max_calls", max}}, a.value("duration_s", 5.0), max);
}

static json perf_snapshot_tool(const json &) {
    json out{{"frame", jobs::frame_stats()}, {"last_tick_age_s", jobs::seconds_since_last_frame()}};
    json realms_j = json::object();
    for (int r = 0; r < realms::COUNT; ++r) {
        if (!agent::realm_present(r)) continue;
        if (r == realms::CLIENT && !agent::lock_status().value("client_allowed", false)) continue;
        json p = agent::rt(r, "perf", json::object(), 3.0);
        if (p.value("ok", false)) realms_j[realms::name(r)] = p["result"];
    }
    out["realms"] = realms_j;
    return ok(out);
}

void register_world() {
    json RO = {{"readOnlyHint", true}};
    json realm_sv = realm_prop("Realm (default server).", false);

    mcp::register_tool({"ents_find", "Find entities",
                        std::string("Lists entities, filtered by class, model and/or distance (filters combine; none "
                                    "= every entity). class and model are case-insensitive globs (\"prop_*\", "
                                    "\"*door*\"). near + radius keep entities within radius of near, nearest first, "
                                    "each with `distance`. Result: {entities: [{id, class, model, name (targetname), "
                                    "nick, pos, ang, distance?}], count (all matches), truncated}. id is the entity "
                                    "index for ent_info, ent_fire, ent_remove (a clientside-only entity has id -1: "
                                    "no tool can address it; use lua_exec in the client realm). Server realm by "
                                    "default; the client sees only networked entities (no targetnames).") + kNeedsMap,
                        json{{"properties", {{"class", {{"type", "string"}, {"description", "Class glob, e.g. prop_physics or prop_*."}}},
                                             {"model", {{"type", "string"}, {"description", "Model path glob, case-insensitive, e.g. *chair*."}}},
                                             {"near", vec_schema("Center of the search sphere, " + std::string(VEC) + ".")},
                                             {"radius", {{"type", "number"}, {"minimum", 0}, {"description", "Radius in Hammer units, with near (default 512)."}}},
                                             {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 5000}, {"description", "Max entities returned (default 100)."}}},
                                             {"realm", realm_sv}}}},
                        RO, [](const json &a) {
                            return rt_realm(a, "realm", realms::SERVER, "ents_find", pass(a, {"class", "model", "near", "radius", "limit"}));
                        }});
    mcp::register_tool({"ent_info", "Entity details",
                        std::string("Details of one entity by index (id 0 = the world): class, model, name, nick, "
                                    "pos, ang, valid, velocity, health, solid, movetype, obb, parent and owner (ids "
                                    "or null), nw_vars, table (the entity's Lua table, cut at depth/limit), and in "
                                    "the server realm keyvalues and, for doors, door {state: "
                                    "closed|opening|open|closing|ajar}. `transmit` tells what reaches the client. An "
                                    "entity that is not on the client answers not_found there: ask both realms. "
                                    "Error not_found for an invalid id.") + kNeedsMap,
                        json{{"properties", {{"id", {{"type", "integer"}, {"minimum", 0}, {"description", "Entity index (from ents_find / players_list)."}}},
                                             {"realm", realm_sv},
                                             {"depth", {{"type", "integer"}, {"minimum", 0}, {"maximum", 4}, {"description", "Depth of the Lua `table` field (default 1)."}}},
                                             {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 2000}, {"description", "Max keys per table in `table` (default 100)."}}}}},
                             {"required", {"id"}}},
                        RO, [](const json &a) { return rt_realm(a, "realm", realms::SERVER, "ent_info", pass(a, {"id", "depth", "limit"})); }});
    mcp::register_tool({"ent_spawn", "Spawn an entity",
                        std::string("Creates an entity in the server realm: ents.Create(class), SetModel, SetPos, "
                                    "SetAngles, SetKeyValue for each keyvalue (strings), Spawn, Activate, then "
                                    "freeze. It stays until removed or the map changes. Result: the entity summary "
                                    "{id, class, model, name, pos, ang}. Error invalid_class.") + kNeedsMap,
                        json{{"properties", {{"class", {{"type", "string"}, {"minLength", 1}, {"description", "Entity class, e.g. prop_physics, npc_citizen."}}},
                                             {"pos", vec_schema("Position, " + std::string(VEC) + " (default: the origin).")},
                                             {"ang", vec_schema("Angles [pitch, yaw, roll] in degrees.")},
                                             {"model", {{"type", "string"}, {"description", "Model path, e.g. models/props_c17/oildrum001.mdl."}}},
                                             {"keyvalues", {{"type", "object"}, {"description", "Keyvalues set before Spawn, e.g. "
                                                                                                "{\"targetname\": \"test\"}."}}},
                                             {"freeze", {{"type", "boolean"}, {"description", "Freeze after spawning (default false)."}}}}},
                             {"required", {"class"}}},
                        json{{"destructiveHint", false}},
                        [](const json &a) { return agent::rt(realms::SERVER, "ent_spawn", pass(a, {"class", "pos", "ang", "model", "keyvalues", "freeze"})); }});
    mcp::register_tool({"ent_remove", "Remove an entity",
                        std::string("Removes an entity by index in the server realm (Entity:Remove, effective at once). Players and the "
                        "world are refused (forbidden); an invalid id gives not_found. Result: {removed: id}.") + kNeedsMap,
                        json{{"properties", {{"id", {{"type", "integer"}, {"minimum", 1}, {"description", "Entity index."}}}}}, {"required", {"id"}}},
                        json{{"destructiveHint", true}}, [](const json &a) { return agent::rt(realms::SERVER, "ent_remove", pass(a, {"id"})); }});
    mcp::register_tool({"ent_fire", "Fire an entity input",
                        std::string("Sends a map I/O input to an entity in the server realm (Entity:Fire(input, "
                                    "param, delay)), e.g. Open, Close, Toggle, Lock, Kill. Returns at once: the "
                                    "effect happens on a later frame, so check it with ent_info or wait_for. An "
                                    "input the entity does not know is ignored silently (no error).") + kNeedsMap,
                        json{{"properties", {{"id", {{"type", "integer"}, {"minimum", 0}, {"description", "Entity index."}}},
                                             {"input", {{"type", "string"}, {"minLength", 1}, {"description", "Input name, e.g. Open."}}},
                                             {"param", {{"type", "string"}, {"description", "Input parameter (default empty)."}}},
                                             {"delay", {{"type", "number"}, {"minimum", 0}, {"description", "Delay in seconds (default 0)."}}}}},
                             {"required", {"id", "input"}}},
                        json{{"destructiveHint", true}}, [](const json &a) { return agent::rt(realms::SERVER, "ent_fire", pass(a, {"id", "input", "param", "delay"})); }});
    mcp::register_tool({"players_list", "List players",
                        std::string("Every player (bots included). Result: {players: [{id (entity index, for player_set), class, "
                        "model, nick, pos, ang, userid, steamid, bot, alive, health, eye_pos, eye_ang, noclip, god (server realm "
                        "only)}], count, maxplayers}.") + kNeedsMap,
                        json{{"properties", {{"realm", realm_sv}}}}, RO,
                        [](const json &a) { return rt_realm(a, "realm", realms::SERVER, "players_list", json::object()); }});
    mcp::register_tool({"player_set", "Move/configure a player",
                        std::string("Changes a player in the server realm: pos teleports it, ang sets its eye "
                                    "angles, noclip switches noclip/walk, god toggles god mode. Only the given "
                                    "fields change. Default player: the first one. Result: {id, nick, pos, ang, "
                                    "eye_ang, noclip, god} read right after; the client sees it on a later frame.") + kNeedsMap,
                        json{{"properties", {{"id", {{"type", "integer"}, {"minimum", 1}, {"description", "Player entity index (players_list `id`). "
                                                                                                          "Default: the first."}}},
                                             {"pos", vec_schema("New position, " + std::string(VEC) + ".")},
                                             {"ang", vec_schema("Eye angles [pitch, yaw, roll] in degrees.")},
                                             {"noclip", {{"type", "boolean"}, {"description", "true = noclip, false = walk."}}},
                                             {"god", {{"type", "boolean"}, {"description", "true = god mode on."}}}}}},
                        json{{"destructiveHint", false}, {"idempotentHint", true}},
                        [](const json &a) { return agent::rt(realms::SERVER, "player_set", pass(a, {"id", "pos", "ang", "noclip", "god"})); }});
    mcp::register_tool({"bots_add", "Add bots",
                        std::string("Adds n bots in the server realm (player.CreateNextBot), named <name>_<k>. They "
                                    "need free player slots: singleplayer (maxplayers 1) has none (error no_slots): "
                                    "map_load with maxplayers: 4 first. Bots do not survive a map load (map_load "
                                    "{bots: N} adds them back). Result: {count, ids}; verbose: true adds `added`, "
                                    "their summaries.") + kNeedsMap,
                        json{{"properties", {{"n", {{"type", "integer"}, {"minimum", 1}, {"maximum", 127}, {"description", "Number of bots."}}},
                                             {"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 127}, {"description", "Same as n."}}},
                                             {"verbose", {{"type", "boolean"}, {"description", "Also each bot's summary."}}},
                                             {"name", {{"type", "string"}, {"description", "Name prefix (default mcpbot)."}}}}}},
                        json{{"destructiveHint", false}}, [](const json &a) -> json {
                            // Issue #57: n or count (declared: see the job tools), checked here since neither is `required`.
                            if (!a.contains("n") && !a.contains("count")) return agent::err("invalid_params", "n: pass the number of bots (count is accepted too)");
                            if (a.contains("n") && a.contains("count") && a["n"] != a["count"])
                                return agent::err("invalid_params", "n and count are the same argument and disagree: pass one");
                            return agent::rt(realms::SERVER, "bots_add", pass(a, {"n", "count", "name", "verbose"}));
                        }});
    json trace_props = {{"start", vec_schema("Start, " + std::string(VEC) + ".")},
                        {"end", vec_schema("End, " + std::string(VEC) + ".")},
                        {"mask", {{"type", {"string", "integer"}},
                                  {"description", "Content mask name (default MASK_SOLID; MASK_SHOT, MASK_OPAQUE, "
                                                  "MASK_ALL...) or number."}}},
                        {"filter", {{"type", "array"}, {"items", {{"type", "integer"}}}, {"description", "Entity indexes the trace ignores (e.g. the player)."}}},
                        {"realm", realm_sv}};
    mcp::register_tool({"trace", "Trace a line",
                        std::string("One util.TraceLine from start to end. Result: hit, hit_world, hit_sky, pos (hit "
                                    "position, or end), normal, fraction (0..1), distance, mat_name, surfaceprop, "
                                    "texture, entity (summary, {id: 0, class: worldspawn} for the world, or null), "
                                    "start_solid, all_solid, hitgroup. For everything a segment crosses (walls, "
                                    "doors, thickness), use trace_through.") + kNeedsMap,
                        json{{"properties", trace_props}, {"required", {"start", "end"}}}, RO,
                        [](const json &a) { return rt_realm(a, "realm", realms::SERVER, "trace", pass(a, {"start", "end", "mask", "filter"})); }});
    json tt_props = trace_props;
    tt_props["max_surfaces"] = {{"type", "integer"}, {"minimum", 1}, {"maximum", 256}, {"description", "Max solids listed (default 32)."}};
    mcp::register_tool({"trace_through", "Surfaces crossed by a segment",
                        std::string("Lists every solid the segment start->end goes through, in order, by repeated "
                                    "traces. Result: {surfaces: [{entry, entry_surface, distance_from_start, exit, "
                                    "exit_surface, thickness}], count, total_thickness, distance, truncated}. A "
                                    "start point inside a solid gives a first entry with entry_surface null. Made "
                                    "for sound propagation through walls and doors.") + kNeedsMap,
                        json{{"properties", tt_props}, {"required", {"start", "end"}}}, RO,
                        [](const json &a) {
                            return rt_realm(a, "realm", realms::SERVER, "trace_through", pass(a, {"start", "end", "mask", "filter", "max_surfaces"}));
                        }});
}

void register_render() {
    json realm_sv = realm_prop("Realm (default server).", false);
    json img ={{"format", {{"type", "string"}, {"enum", {"jpeg", "png"}}, {"description", "Default jpeg."}}},
                {"quality", {{"type", "integer"}, {"minimum", 1}, {"maximum", 100}, {"description", "JPEG quality (default 90; 80 when shrunk by "
                                                                                                    "default)."}}},
                {"w", {{"type", "integer"}, {"minimum", 16}, {"maximum", 3840}, {"description", "Width in pixels (default: the window's, at most "
                                                                                                "960)."}}},
                {"h", {{"type", "integer"}, {"minimum", 16}, {"maximum", 2160}, {"description", "Height in pixels (default: scaled with the "
                                                                                                "width)."}}},
                {"full", {{"type", "boolean"}, {"description", "Full window size, not shrunk (default false). "
                                                               "Ignored with w, h, crop or scale."}}},
                {"wait_frames", {{"type", "integer"}, {"minimum", 1}, {"maximum", 120}, {"description", "Frames to wait before capturing."}}}};
    json shot_args = img;
    shot_args["crop"] = {{"type", "object"},
                         {"properties", {{"x", {{"type", "integer"}, {"minimum", 0}}}, {"y", {{"type", "integer"}, {"minimum", 0}}},
                                         {"w", {{"type", "integer"}, {"minimum", 1}}}, {"h", {{"type", "integer"}, {"minimum", 1}}}}},
                         {"required", {"x", "y", "w", "h"}},
                         {"additionalProperties", false},
                         {"description", "Capture only this rectangle (pixels of the picture you would get; origin "
                                         "top-left)."}};
    shot_args["scale"] = {{"type", "number"}, {"minimum", 1}, {"maximum", 16},
                          {"description", "Enlarge by this factor (1-16), as a PNG: crop + scale reads HUD elements."}};
    shot_args["scale_filter"] = {{"type", "string"}, {"enum", {"nearest", "smooth"}},
                                 {"description", "nearest (default) or smooth (bilinear)."}};
    shot_args["source"] = {{"type", "string"}, {"enum", {"auto", "render", "engine_jpeg"}},
                           {"description", "auto (default): render with a map, else engine_jpeg. engine_jpeg: the "
                                           "engine's `jpeg` command (no format, w, h, quality)."}};
    mcp::register_tool({"screenshot", "Take a screenshot",
                        "Client only (unsupported on srcds). Captures what the game shows and returns an MCP image "
                        "plus {source, format, w, h, method, bytes}. Default: shrunk to at most 960 px wide, JPEG "
                        "quality 80 (result downscaled_from); `full: true` gives the full window; `wait_frames` "
                        "waits before capturing (a lua_exec's effect, a spawn). An image over 8 MB once encoded is "
                        "never sent: retaken at lower quality (size_capped: true) or result_too_large. `crop` {x, y, "
                        "w, h} captures only that rectangle; `scale` 1-16 enlarges it as a png: to read a small HUD "
                        "element, crop it and scale 8 (w/h render the view again without the HUD). `source`: auto "
                        "(default), render (what the local player sees; needs a map and the client realm; debug_draw "
                        "is visible) or engine_jpeg (the engine's own `jpeg` command: the only way to see the main "
                        "menu, a VGUI2 dialog or a loading screen; it works while other windows cover the game; the "
                        "module reads the file the engine wrote and deletes it; format, w, h, quality, crop and "
                        "scale are not applied and are listed in `ignored`). Errors: realm_unavailable (render "
                        "without a map), unsupported (srcds), client_locked, capture_timeout (game minimized or "
                        "frozen), capture_failed (the file could not be taken; it stays and is named). Example: "
                        "{\"source\": \"engine_jpeg\"} at the main menu.",
                        json{{"properties", shot_args}}, json{{"readOnlyHint", true}}, screenshot_tool});
    json from = img;
    from["pos"] = vec_schema("Camera position, " + std::string(VEC) + ".");
    from["ang"] = vec_schema("Camera angles [pitch, yaw, roll] in degrees.");
    from["fov"] = {{"type", "number"}, {"minimum", 1}, {"maximum", 179}, {"description", "Field of view in degrees (default 90)."}};
    mcp::register_tool({"screenshot_from", "Screenshot from a viewpoint",
                        "Captures the scene from an arbitrary camera (pos, ang, fov) as an MCP image; the player "
                        "does not move. Client only (unsupported on srcds), with a loaded map. Without w/h a "
                        "temporary CalcView hook moves the view for 3 frames (shrunk to 960 px like screenshot; "
                        "full: true for the full size); with w/h it renders off-screen at that size. The local "
                        "player's body is drawn; debug_draw primitives are visible.",
                        json{{"properties", from}, {"required", {"pos", "ang"}}}, json{{"readOnlyHint", true}}, screenshot_from_tool});
    json prim = {{"type", "object"},
                 {"properties",
                  {{"type", {{"type", "string"}, {"enum", {"line", "arrow", "box", "sphere", "text"}}}},
                   {"from", vec_schema("line / arrow: start point.")},
                   {"to", vec_schema("line / arrow: end point (the arrow head).")},
                   {"head", {{"type", "number"}, {"minimum", 0}, {"description", "arrow: head length in units (default a quarter "
                                                                                 "of the length)."}}},
                   {"pos", vec_schema("box: origin of mins/maxs; sphere: center; text: position.")},
                   {"ang", vec_schema("box: rotation [p,y,r] (default 0,0,0).")},
                   {"mins", vec_schema("box: corner relative to pos (default [-8,-8,-8]).")},
                   {"maxs", vec_schema("box: corner relative to pos (default [8,8,8]).")},
                   {"min", vec_schema("box given as a world-space AABB instead of pos/mins/maxs: lower corner.")},
                   {"max", vec_schema("box as a world-space AABB: upper corner.")},
                   {"radius", {{"type", "number"}, {"description", "sphere radius in units (default 8)."}}},
                   {"text", {{"type", "string"}, {"description", "text to draw, facing the camera."}}},
                   {"scale", {{"type", "number"}, {"description", "text scale (default 0.25)."}}},
                   {"color", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 4}, {"description", "[r, g, b] or [r, g, b, a], 0-255 (default red)."}}},
                   {"ignore_z", {{"type", "boolean"}, {"description", "Draw through walls (default true)."}}}}},
                 {"required", {"type"}},
                 {"additionalProperties", false}};
    mcp::register_tool({"debug_draw", "Draw debug primitives",
                        "Client only (unsupported on srcds). Draws 3D lines, arrows, wireframe boxes and spheres, "
                        "and text in the game world (a map must be loaded), visible on screen and in screenshot / "
                        "screenshot_from. They add up across calls and expire after `duration` seconds of game time "
                        "(0 = until debug_clear or the next map). Example: {\"primitives\": [{\"type\": \"line\", "
                        "\"from\": [0, 0, 64], \"to\": [500, 0, 64]}, {\"type\": \"text\", \"pos\": [0, 0, 100], "
                        "\"text\": \"spawn\"}], \"duration\": 30}.",
                        json{{"properties", {{"primitives", {{"type", "array"}, {"items", prim}, {"minItems", 1}, {"maxItems", 5000}, {"description", "Shapes to draw (see the example)."}}},
                                             {"duration", {{"type", "number"}, {"minimum", 0}, {"description", "Lifetime in seconds of game time (default 10; 0 = until debug_clear)."}}}}},
                             {"required", {"primitives"}}},
                        json{{"destructiveHint", false}},
                        [](const json &a) {
                            json refused = srcds_refusal("debug_draw");
                            return refused.is_null() ? agent::rt(realms::CLIENT, "debug_draw", pass(a, {"primitives", "duration"})) : refused;
                        }});
    mcp::register_tool({"debug_clear", "Clear debug primitives", "Client only (unsupported on srcds). Removes every primitive drawn by debug_draw (client realm). Result: {cleared: count}.", json::object(),
                        json{{"destructiveHint", false}, {"idempotentHint", true}},
                        [](const json &) {
                            json refused = srcds_refusal("debug_clear");
                            return refused.is_null() ? agent::rt(realms::CLIENT, "debug_clear", json::object()) : refused;
                        }});

    // Sound.
    mcp::register_tool({"sound_emit", "Emit a sound",
                        std::string("Plays a sound once, from a position (EmitSound) or from an entity "
                                    "(Entity:EmitSound, it follows the entity). Pass pos or ent. `name` is a "
                                    "soundscript name or a path under sound/ (error not_found if neither exists). "
                                    "Server realm by default (networked); realm client plays it locally. Returns at "
                                    "once. To see what the engine and the hooks received, run sound_trace meanwhile.") + kNeedsMap,
                        json{{"properties", {{"name", {{"type", "string"}, {"minLength", 1}, {"description", "Soundscript name or path relative to sound/."}}},
                                             {"pos", vec_schema("Where to play it, " + std::string(VEC) + " (or ent).")},
                                             {"ent", {{"type", "integer"}, {"minimum", 0}, {"description", "Entity index to play it from (or pos)."}}},
                                             {"level", {{"type", "integer"}, {"minimum", 0}, {"maximum", 511}, {"description", "Sound level in dB, default 75."}}},
                                             {"pitch", {{"type", "integer"}, {"minimum", 0}, {"maximum", 255}, {"description", "Default 100."}}},
                                             {"volume", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}, {"description", "Default 1."}}},
                                             {"dsp", {{"type", "integer"}, {"minimum", 0}, {"maximum", 255}, {"description", "DSP preset, default 0."}}},
                                             {"realm", realm_sv}}},
                             {"required", {"name"}}},
                        json{{"destructiveHint", false}},
                        [](const json &a) { return rt_realm(a, "realm", realms::SERVER, "sound_emit", pass(a, {"name", "pos", "ent", "level", "pitch", "volume", "dsp"})); }});
    mcp::register_tool({"sound_trace", "Trace emitted sounds",
                        std::string("Records the sounds the game emits through the EntityEmitSound hook during "
                                    "duration_s (or until max_calls), then removes its recorder (behaviour "
                                    "unchanged). Waits the whole duration (can run as an MCP task). Result: {event, "
                                    "calls: [{t, sound: {name, level, pitch, volume, dsp, channel, pos, entity}}], "
                                    "recorded, total_calls, capped}. Not seen: surface.PlaySound (UI sounds), and "
                                    "sounds a hook running before the recorder suppressed.") + kNeedsMap,
                        json{{"properties", {{"duration_s", {{"type", "number"}, {"minimum", 0.1}, {"maximum", 600}, {"description", "Recording length in seconds (default 5)."}}},
                                             {"max_calls", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10000}, {"description", "Stop after this many sounds (default 100)."}}},
                                             {"realm", realm_sv}}}},
                        json{{"readOnlyHint", true}}, sound_trace_tool});
    mcp::set_task_support("sound_trace", "optional");

    // Performance.
    mcp::register_tool({"perf_snapshot", "Performance snapshot",
                        "Quick performance numbers of this game process. Result: {frame: {fps, frametime_avg_ms, "
                        "frametime_max_ms} over the last 256 frames, last_tick_age_s (large = frozen), realms: "
                        "{menu|client|server: {lua_memory_kb, entity_count, frametime}}}. Mind the frame cap (status "
                        "fps_max: 20 on a light test client). Per-hook costs: perf_hook_cost.",
                        json::object(), json{{"readOnlyHint", true}}, perf_snapshot_tool});
}

}  // namespace tools
