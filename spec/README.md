# NightMare Network specification 1.2

What a node has to do to be part of the network, in a form any language can implement. Version 1.0 described what the C++ library did; 1.1 adds identity, hosted nodes, types and the TCP link; 1.2 adds bridges, sleeping nodes, info, telemetry, the console, configs and time. A reader still understands older nodes, but a node claims 1.2 only when it follows every rule.

It has three layers: **Types** (what a thing is), **Core** (what a node publishes and how it behaves) and **Links** (how messages travel).

| File | Contains |
| --- | --- |
| [nmnw.yaml](nmnw.yaml) | Data: topics, limits, enums, value types, document layouts |
| [rules.yaml](rules.yaml) | Behaviour, as numbered rules |
| [types.yaml](types.yaml) | Types: what a light, a vacuum or an air conditioner must offer |
| [links/tcp.md](links/tcp.md) | The encrypted TCP link, with test vectors |
| [cases/](cases/) | Examples every implementation must pass |
| [check.py](check.py) | Checks the spec is consistent with itself (`python spec/check.py`) |

## Implementing it

1. Generate the data from `nmnw.yaml`. Do not copy constants by hand.
2. Write the behaviour in your language, following `rules.yaml`.
3. Run every file in `cases/` against your code. An implementation conforms to a version when every case up to it passes.

No generator or case runner exists yet.

## Scope

The spec covers presence (status), identity, the resource manifest, values (state, set), actions (invoke), events, types, the TCP link, bridges, sleeping nodes, device info, system telemetry, the console, configs and time.

Not covered yet: jobs, network telemetry, the hardware document, the consume manifest, gateway documents, OTA and the [ESP-NOW link](../docs/modules/espnow-protocol.md). For these the [docs](../docs/) and the C++ remain the reference.

## Arguments

Each argument of an action is declared as required or optional. That declaration tells callers what to send. Whether to refuse a call that does not match it is the owner's decision (ARG-2). In the C++ library, `NM_ENABLE_ACTION_PAYLOAD_ASSERTION` turns the refusal on.

## Versions

The version is `MAJOR.MINOR`.

- **Minor** adds something older nodes can ignore: a field, a topic, a trailing manifest element, a rule. Nodes with the same major version always work together.
- **Major** breaks that, and needs every node updated together.

A new case records the version that introduced it (`since: "1.1"`; absent means 1.0), so an implementation of 1.0 runs only the 1.0 cases.

Document version numbers on the wire, such as manifest encoding 3, are separate and stay as they are.

## Changing it

A change to behaviour on the wire changes the spec, its cases, the code and the docs together. Add the case first. Rule IDs are never renumbered or reused.
