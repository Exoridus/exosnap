# ExoSnap documentation

`main` describes the current product and system. Pull requests, Git and releases describe how they changed.

## Find the authoritative document

| Question | Authority |
|---|---|
| What can a user do, and what are the defaults? | [Product specification](product-spec.md) |
| What is not supported or not broadly verified? | [Known limitations](../KNOWN_LIMITATIONS.md) |
| How is the current system constructed? | [Architecture overview](architecture/overview.md) |
| How do I build, test or debug it? | [Build and test](dev/build-and-test.md), [harnesses and tracing](dev/harness-and-tracing.md) |
| How do I verify and release it? | [Release checklist](release-checklist.md), [release verification](dev/release-verify.md) |
| What should happen next? | [Roadmap](roadmap.md) |
| How do I resolve a recording problem? | [Troubleshooting](troubleshooting.md) |
| What leaves the machine? | [Privacy policy](../PRIVACY.md), [privacy review](privacy-review.md) |

## Architecture

Read the overview first, then the subsystem being changed. These documents own constraints and rationale, not another copy of UI policy.

| Subsystem | Documents |
|---|---|
| Recording | [Capture and preview](architecture/capture-and-preview.md), [recording pipeline](architecture/recording-pipeline.md), [timing and CFR](architecture/timing-and-cfr.md) |
| Media | [Audio](architecture/audio.md), [encoding and containers](architecture/encoding-and-containers.md), [color management](architecture/color-management.md), [Edit and Export](architecture/edit-and-export.md) |
| Application | [Frontend](architecture/frontend.md), [configuration and persistence](architecture/configuration-and-persistence.md), [diagnostics](architecture/diagnostics.md) |
| Trust | [Updates and security](architecture/update-and-security.md), [verification boundaries](architecture/verification-boundaries.md) |

## Developer workflows

[Live Verify](dev/live-verify.md) documents the local application/updater control channel. [Release verification](dev/release-verify.md) explains candidate lanes and environment restoration. [Build and test](dev/build-and-test.md) covers Rust verifier development. [Verification guest](dev/release-verify-vm.md) describes disposable Windows runs. [C++ conventions and coding standards](dev/cpp-conventions.md) covers layout, naming, approved A01-A15 practices and C01-C09 decisions.

[Soak and recovery drills](dev/soak-and-recovery-drills.md), [encoder-quality measurement](dev/encoder-quality-matrix.md) and [static analysis](dev/static-analysis.md) are focused runbooks. Repository-local READMEs describe the adjacent tool rather than duplicating these contracts.

## Maintaining this system

Before adding a document, ask whether a future contributor needs the information to understand or safely modify the current system. If not, leave it in the pull request, tests or private untracked working notes. If yes, update the existing authority above. Add a new document only for a subject with no suitable owner.

Product changes update the product specification in the same change. Architecture changes preserve current ownership, ordering, failure and security constraints. Developer guides describe commands that exist. Accepted future designs state `Status: Accepted, not implemented` or the precise remaining unimplemented scope. Once implemented, distribute their current contracts to the appropriate authorities and remove the design document.

Do not add numbered decision archives, completed implementation plans, duplicate product specifications, generated audit histories or links to private working material. A rejected approach earns space only when its rationale prevents a plausible correctness or safety regression. Preserve the lesson, not the sequence of attempts. `CHANGELOG.md` and legal component provenance have different, intentionally historical responsibilities.

Run the documentation checks described in [Build and test](dev/build-and-test.md) after changing navigation, moving documents or adding source references.

## Editorial and comment standards

Apply these rules to the README, product specification, architecture documents, developer runbooks, accepted design records, and developer-facing C++, QML, and Rust comments. They complement the structural gate (`exo-verify docs check`) and source-hygiene checks (`cargo exo-dev check source-hygiene`) without adding a prose linter.

- **Match the document's role.** Keep quick starts, operational runbooks, product behavior reference, and architecture rationale in their owning documents above rather than mixing roles in one file.
- **Write plain, direct English.** Use active voice, present tense, and the real symbol, type, CMake preset, CLI flag, config key, and diagnostic ID names. Cut AI filler, vague claims, promotional openings, hedging beyond explicit limits, and decorative punctuation; developer docs and comments use ASCII punctuation (no em dashes, curly quotes, or decorative emojis).
- **Keep commands and references current.** Every documented CMake preset, `cargo exo-dev` command, path, and heading link must match the current tree and pass `exo-verify docs check`.
- **Ground technical and hardware claims in evidence.** State the exact build configuration, GPU or driver scope, platform boundary, and unverified limits. Never present offscreen or simulated tests as proof of real capture, NVENC encoding, audio sync, or native D3D11 presentation.
- **Write contractual C++, QML, and Rust comments.** Document non-obvious behavior, units (such as ms, Hz, bytes, or normalized ranges), defaults, ownership and lifetime, thread affinity, nullability, side effects, and `HRESULT` or error-code outcomes. Do not restate names, types, or signatures, do not add empty doc tags or JavaScript/TSDoc syntax, and never embed task IDs, PR or commit history, private paths, or agent narratives.
- **Review material documentation changes independently.** Check consequential behavior, support-boundary, and diagnostic claims against current source, tests, or recorded receipts outside the drafting pass.
