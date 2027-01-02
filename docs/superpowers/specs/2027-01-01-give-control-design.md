# Give control: hand the radio to one client from the status page

## Intent

The operator wants to pick, from the Connected Clients table, which listener tunes the radio.
Today the server picks by itself (the longest-connected client that the settings allow to tune),
and a client the settings do not allow can never be given it.

## Goals

- A **Give control** button on every row of the Connected Clients table, beside Disconnect.
- Pressing it makes that client the controller at once. The previous controller listens only.
- It works for any SDR client, including one the settings would not let tune (an outside client
  with outside tuning off, a browser client with browser tuning off). The grant is for that one
  connection; the settings still decide for everyone else.

## Non-goals

- No grant that outlives the connection: nothing is saved to the config file, and a client that
  reconnects is an ordinary client again.
- No "take control back" button. Giving control to another client, or disconnecting the holder,
  ends a grant.
- No change to either wire protocol. Clients learn of it through the state and client-sync
  messages they already get when control changes.

## Anti-goals

- The grant must not weaken **Client Control: Locked**. Locked still means nobody tunes.
- It must not be reachable without what `/api/disconnect` needs (home network, token if set,
  not read-only).

## Approaches

1. **The grant overrides the settings for one client (chosen by the operator).** Keeps the radio
   closed to the public while one person is handed it.
2. The button only works for clients the settings already allow. Simpler, but with outside
   tuning off it would be disabled for nearly every visitor.
3. Turning outside tuning on for a moment, by hand. Rejected: it opens the radio to everyone.

## Design

- `Server` gets `granted_` (a connection id, 0 for none). `mayControl(c)` is also true when
  `c.id == granted_`, so the existing places that take control away from a client that may no
  longer have it leave a granted client alone.
- `POST /api/control` with `{"id": N}`, guarded by `webAllowed(c, req, true)` as
  `/api/disconnect` is. For a live SDR client: set `granted_` and `controller_` to N, drop any
  held retune of the previous controller, call `broadcastControlChange()`, log it, record an
  event, and answer with the state JSON. Unknown id: 404, as `/api/disconnect`.
  A client that the settings already allow is not recorded in `granted_`; it only becomes the
  controller.
- `dropDead()` clears `granted_` when that connection goes, then chooses a controller as now.
- The retune limit for outside clients still applies to a granted outside client.
- Status page: the button is in the last column with Disconnect. It is disabled when the page is
  read-only, when Client Control is Locked, and on the row that already has control. The message
  line says "Client #N now controls the radio."
- Tests: in `tests/test_security.cpp`, `/api/control` joins the lists of paths that need the
  token and the home network. A server test: two clients, give control to the second, its state
  says it controls and the first's says it does not; a client the settings exclude gets control
  when granted, and loses nothing when the listing settings are saved again; after it
  disconnects, control goes back to a client the settings allow.
- README: one line under the status page's description of the client table.
