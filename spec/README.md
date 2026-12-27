# NightMare Network specification 1.3

1.3 is a draft that adds the SUB rules to 1.2, final since 26 December 2026. The C++ library follows most of it and says in [implementations/cpp.md](implementations/cpp.md) what it does not do yet.

What a node has to do to be part of the network, in a form any language can implement. Version 1.0 described what the C++ library did; 1.1 adds identity, hosted nodes, types and the TCP link; 1.2 adds bridges, sleeping nodes, info, telemetry, the console, configs, time, gateways, the ESP-NOW link, jobs and updates; 1.3 how subscriptions fit a gateway's limit. A reader still understands older nodes, but a node claims 1.2 only when it follows every rule for the parts it has. Links, gateways, using others, jobs and updates are parts a node may not have; the rest is for every node.

It has three layers: **Types** (what a thing is), **Core** (what a node publishes and how it behaves) and **Links** (how messages travel).

| File | Contains |
| --- | --- |
| [nmnw.yaml](nmnw.yaml) | Data: topics, limits, enums, value types, document layouts |
| [rules.yaml](rules.yaml) | Behaviour, as numbered rules |
| [types.yaml](types.yaml) | Types: what a light, a vacuum or an air conditioner must offer |
| [links/session.md](links/session.md) | The session every link to a gateway carries, with test vectors |
| [links/espnow.md](links/espnow.md) | The ESP-NOW link |
| [links/tcp.md](links/tcp.md) | The TCP link |
| [implementations/cpp.md](implementations/cpp.md) | What the C++ library has beyond the specification |
| [cases/](cases/) | Examples every implementation must pass |
| [check.py](check.py) | Checks the spec is consistent with itself (`python spec/check.py`) |

## Implementing it

1. Generate the data from `nmnw.yaml`. Do not copy constants by hand.
2. Write the behaviour in your language, following `rules.yaml`.
3. Run every file in `cases/` against your code. An implementation conforms to a version when every case up to it passes.

No generator or case runner exists yet.

## Scope

The spec covers what goes over the network: presence, identity, the manifests, values, actions, events, types, links, gateways, bridges, sleeping nodes, info, telemetry, the console, configs, time, jobs and updates.

Two formats are still only described in the docs: the signed [update manifest](../docs/architecture/ota.md#manifest), and the wire bytes of ESP-NOW with older firmware.

What only the C++ library has, such as `REBOOT` and `NETWORK`, is in [implementations/cpp.md](implementations/cpp.md). An implementation documents its own additions the same way.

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
