# Contributing

Start with a reproducible issue. Include the release tag, map, host or guest role, steps, and what each player saw. Check the known issues before filing a new report. [Open issues](https://github.com/hypnotoadtrance/silverfish-coop/issues) · [Known issues](docs/KNOWN-ISSUES.md)

## Submit a change

1. Fork the repository and branch from the project’s `main`.
2. Read the gameplay and testing rules before changing integration code. [AGENTS.md](AGENTS.md) · [Design](docs/DESIGN.md) · [Integration status](docs/IN-GAME-INTEGRATION.md)
3. Run focused tests for the affected path. Group related live checks in muted, isolated replicas with copied saves.
4. Open a pull request against `main`. Describe the player-visible change, affected roles and maps, tests run, and what still needs a human playtest. Identify material AI assistance.

Keep game files, extracted assets, private saves, passwords, invitations, and build output out of Git and public reports.

## Build and test

Use the stock game, the pinned dependencies, and a Windows checkout for native builds and live tests. Source reviews, documentation changes, and portable tests can run in an ordinary clone. [Test staging](docs/PLAYING-COOP.md#stage-the-development-build) · [Native build guide](native/README.md) · [Release verification](docs/RELEASING.md) · [Video review](docs/VIDEO-REVIEW.md)

If you use a coding agent, start it in the checkout and give it the issue, expected behavior, and affected role or map. Review its diff and test evidence before opening a pull request. Isolated playtest operators can read session state and submit supported actions through the local command interface. [Machine-readable controls](docs/PLAYING-COOP.md#machine-readable-controls)
