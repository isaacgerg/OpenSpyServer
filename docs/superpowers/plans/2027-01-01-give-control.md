# Give Control Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A Give control button on each row of the status page's Connected Clients table that makes that client the radio's controller.

**Architecture:** `Server` remembers one granted connection id; `mayControl()` is true for it whatever the settings say. A new `POST /api/control` sets it and the controller, and tells every client. The status page's table calls it.

**Tech Stack:** C++17, the project's own HTTP server and test harness (`tests/*.cpp`, `ctest --test-dir build`), the page's JavaScript inside `src/webui.cpp`.

**Spec:** `docs/superpowers/specs/2027-01-01-give-control-design.md`

## Global Constraints

- Client Control: Locked (`allowControl_ == false`) still means nobody tunes.
- `/api/control` is guarded exactly as `/api/disconnect`: `webAllowed(c, req, true)`.
- Nothing about a grant is written to the config file. No wire protocol change.
- Build: `cmake --build build -j`. Tests: `ctest --test-dir build --output-on-failure`.

## Review Focus

- Giving control to a client that has already gone (stale page): 404, and control does not move.
- Giving control while Locked: the request is refused with 409 and nothing changes.
- Saving the listing or browser settings while a granted outside client holds control: it keeps control.
- The granted client disconnects: the grant is forgotten (a later connection never inherits it), and control goes to a client the settings allow.
- A body with no `id`, or an id of a web (non-SDR) connection: 404.

---

### Task 1: The grant and `POST /api/control`

**Files:**
- Modify: `src/server.cpp` (`mayControl` near line 478, members near 536, the `/api/disconnect` handler near 1685, `dropDead` near 2832)
- Test: `tests/test_server.cpp`, `tests/test_security.cpp`

**Interfaces:**
- Produces: `POST /api/control` with body `{"id": N}`. 200 with the state JSON (as `/api/state`) when N is a live SDR client; 404 `{"error":"client not found"}` otherwise; 409 `{"error":"client control is locked"}` when `allowControl_` is false; the token, home-network and read-only answers of `webAllowed`.

- [ ] **Step 1: Write the failing tests**

In `tests/test_server.cpp`, after `listenersFromOutsideCannotTuneOrTakeEveryPlace`, with two small helpers beside `postDirectory`: `giveControl(port, id)` posting `/api/control` as that function posts, and `clientOf(stateJson, peerPrefix)` returning `{id, can_control}` of the client whose `"peer"` starts with the prefix (id 0 if absent).

```cpp
TEST(theOwnerGivesControlToAnyClient)
{
    ServerProcess server({"--outside", "127.0.0.2"});
    SpyFrom home("127.0.0.1", server.port());
    SpyFrom stranger("127.0.0.2", server.port());
    CHECK(home.control == 1 && stranger.control == 0);
    auto st = [&] { return httpExchange(server.port(), "GET /api/state HTTP/1.1\r\nHost: localhost\r\n\r\n"); };
    const uint64_t strangerId = clientOf(st(), "127.0.0.2:").first, homeId = clientOf(st(), "127.0.0.1:").first;
    CHECK(strangerId && homeId);

    CHECK(giveControl(server.port(), 999999).find("404 Not Found") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.1:").second);                          // control did not move

    CHECK(giveControl(server.port(), strangerId).find("200 OK") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.2:").second && !clientOf(st(), "127.0.0.1:").second);

    // saving the settings that exclude it does not take it away
    CHECK(postDirectory(server.port(), "{\"directory_outside_max\":100}").find("200 OK") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.2:").second);

    // locked: nobody controls, and control cannot be given
    const std::string lock = "{\"allow_control\":false}", unlock = "{\"allow_control\":true}";
    CHECK(postSettings(server.port(), lock).find("200 OK") != std::string::npos);
    CHECK(!clientOf(st(), "127.0.0.2:").second);
    CHECK(giveControl(server.port(), homeId).find("409") != std::string::npos);
    CHECK(postSettings(server.port(), unlock).find("200 OK") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.2:").second);                          // the grant outlived the lock

    // given back to a client the settings allow
    CHECK(giveControl(server.port(), homeId).find("200 OK") != std::string::npos);
    CHECK(clientOf(st(), "127.0.0.1:").second && !clientOf(st(), "127.0.0.2:").second);

    // granted again, then it leaves: control returns to home, and the next stranger inherits nothing
    CHECK(giveControl(server.port(), strangerId).find("200 OK") != std::string::npos);
    close(stranger.fd); stranger.fd = -1;
    std::this_thread::sleep_for(300ms);
    CHECK(clientOf(st(), "127.0.0.1:").second);
    SpyFrom next("127.0.0.2", server.port());
    CHECK(next.control == 0);
}
```

(`postSettings` is `postDirectory` for `/api/settings`; add it if the file has none. If `SpyFrom`'s destructor closes `fd`, guard it against -1.)

In `tests/test_security.cpp`: add `"/api/control"` to the path lists in `anotherSiteCannotUseTheOwnersBrowser` and `aTokenIsNeededWhereOneIsSet`, and next to the existing `/api/disconnect` 404 check near line 547 add
`CHECK(has(http(server.port(), post("/api/control", "{\"id\":999}", h)), "404 Not Found"));` and the same with body `{}`. Where that file checks that `--web-readonly` refuses `/api/disconnect`, check `/api/control` too.

- [ ] **Step 2: Build and run; the new checks fail**

Run: `cmake --build build -j && ctest --test-dir build --output-on-failure -R "test_server|test_security"`
Expected: FAIL in `theOwnerGivesControlToAnyClient` and the `/api/control` lines (404 from an unknown path where 401/403/409/200 is wanted).

- [ ] **Step 3: Implement**

- Member `uint64_t granted_ = 0;` beside `controller_`.
- `mayControl(c)`: `c.isSdrClient() && !c.dead && (c.id == granted_ || <the existing rule>)`.
- Handler `POST /api/control`, beside `/api/disconnect` and shaped like it. After `webAllowed`: 409 if `!allowControl_`; find the live SDR client with that id, else 404. Then: `granted_` = its id if the existing rule alone would not let it control, else 0; `controller_` = its id; `held_.reset()`; `broadcastControlChange()`; `logLine("info", "client %s (%s) given control via Web UI", ...)`; `recordEvent(c.peer, "gave control to " + peer + " (" + name + ")")`; answer 200 with `web::serializeStateJson(buildSnapshot())`.
- `dropDead()`: where it clears `controller_` for a departing connection, clear `granted_` the same way.

- [ ] **Step 4: Build and run all tests**

Run: `cmake --build build -j && ctest --test-dir build --output-on-failure`
Expected: all pass.

- [ ] **Step 5: Commit**

`git add src/server.cpp tests/test_server.cpp tests/test_security.cpp && git commit -m "Give control of the radio to one client: POST /api/control"`

### Task 2: The button, and the README

**Files:**
- Modify: `src/webui.cpp` (the client row near line 693, `disconnectClient` near 800), `README.md` (line 73), `src/mcp.cpp` only if its text lists the web API's paths
- Test: `tests/test_server.cpp` or wherever the page's HTML is already checked (`grep -n "disconnectClient\|Disconnect" tests/*.cpp`)

**Interfaces:**
- Consumes: `POST /api/control` from Task 1.

- [ ] **Step 1: Write the failing test**

Where a test already fetches `/` and checks the page's text, add `CHECK(page.find("giveControl(") != std::string::npos);` and `CHECK(page.find(">Give control<") != std::string::npos);`. If no test reads the page, add one `TEST(thePageOffersToGiveControl)` that does.

- [ ] **Step 2: Build and run; it fails**

Run: `cmake --build build -j && ctest --test-dir build --output-on-failure -R test_server`

- [ ] **Step 3: Implement**

- In the row's last cell, before Disconnect: `<button type="button" class="btn-sm" onclick="giveControl(ID)">Give control</button>`, with `disabled` when `s.read_only || !s.allow_control || c.can_control`, and a small gap between the two buttons that still fits the cell on a narrow screen (wrap, do not widen the table).
- `async function giveControl(id)`: `disconnectClient` with `/api/control` and the message `'Client #'+id+' now controls the radio.'`. Share the fetch between the two functions rather than copying it.
- README line 73: "It also changes the radio settings, disconnects clients and gives control of the radio to a client of your choice, whatever the settings for outside and browser clients say." Keep the line width of its neighbours.

- [ ] **Step 4: Build, run all tests, and look at it**

Run: `cmake --build build -j && ctest --test-dir build --output-on-failure`
Then start `build/openspyserver --device sim --port 5599 --web-port 5598` (check `--help` for the sim device's spelling), connect two clients with `build/oss-cli`, press the button in a browser, and see the Control column and the message change. Stop the server.

- [ ] **Step 5: Commit**

`git add src/webui.cpp README.md tests && git commit -m "Status page: a Give control button for each client"`
