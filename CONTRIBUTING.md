# Contributing to ExoSnap

ExoSnap is a Windows-native screen recorder: a C++ recording engine with a Qt 6 / Qt Quick UI. It is pre-v1 preview software and changes quickly.

## Before you start

- **Bugs and feature requests:** open a GitHub issue. For a recording bug, include the app version, GPU and driver version, capture source, and the selected container/codec. Review logs before attaching them.
- **Security issues:** do not open a public issue. Follow [SECURITY.md](SECURITY.md).
- **Large or behavioural changes:** open an issue first so the approach can be agreed before you write code. `docs/product-spec.md` is authoritative for user-visible behaviour, defaults, navigation, and terminology; a change that moves any of those updates the spec in the same pull request.
- **Documentation:** [docs/README.md](docs/README.md) maps product, architecture, developer workflow and accepted future-design authorities. Private working notes remain untracked.
- [AGENTS.md](AGENTS.md) holds the repository rules (architecture boundaries, source hygiene, commit and validation expectations). It applies to human and automated contributors alike.

## Documentation ownership

The current tree describes the current system. Pull requests, commits and releases retain development history. Update the existing canonical document before adding another. A durable explanation belongs in documentation only when a future contributor needs it to understand or safely modify ExoSnap.

User-visible behavior belongs in the product specification, constraints/rationale in thematic architecture, operational commands in developer guides and future priorities in the roadmap. Accepted unimplemented designs state their exact status. Once implemented, absorb their contracts into the current authorities and remove the completed design. Do not create numbered decision archives or preserve superseded implementations for historical completeness.

Prefer a self-contained invariant in a source comment over a documentation pointer. Use a link to current architecture only for genuinely larger context. Run the documentation gate from [Build and test](docs/dev/build-and-test.md) after moves or navigation changes. Keep private evidence and plans untracked. The changelog and legal notices retain their separate responsibilities.

## Development environment

- Windows 10/11 x64, Visual Studio 2022 with **Desktop development with C++**, CMake 3.27 or newer, and Git.
- An NVIDIA GPU with NVENC is needed to exercise recording; most of the test suite runs without one.

```powershell
git clone https://github.com/Exoridus/exosnap.git
cd exosnap
git switch -c my-change origin/next

cmake --preset windows-x64-ninja-debug
cmake --build --preset windows-x64-ninja-debug-exosnap

cargo exo-dev test                                    # whole suite (builds that tree first)
cargo exo-dev test --filter recorder_core.            # one binary
```

## Making a change

1. Work on a branch off `origin/next` for features and general fixes. `next` is the development default. For a Stable patch, branch from `origin/main` and merge the patch back into `next` after it lands. `main` tracks the latest Stable release.
2. Keep the change scoped to one subsystem where you can. Follow the approved [C++ conventions and coding standards](docs/dev/cpp-conventions.md): A01-A15 and C01-C09 are the defaults, and the blanket B01-B06 bans are rejected for this native Windows C++ codebase.
3. Business and product policy stays in C++. QML owns presentation, layout, and interaction only.
4. Add or update focused tests for what you changed. `cargo exo-dev test` is the entry point.
5. Run `cargo exo-dev verify --fast` while iterating and `cargo exo-dev verify --full` before pushing. The git hooks use the same entry point; CI runs the full gate again.
6. Open a pull request against `next` with `cargo exo-dev pr open`, or pass `--base main` for a Stable patch. Describe what changed, what validates it, and any product, architecture or workflow updates the change required.

## Visual review evidence for UI changes

For a PR changing visible Qt Quick UI, maintain a structured **Visual evidence** section in the PR description with the cumulative collection of relevant, currently valid screenshots and clips. Add new visible states, replace only captures whose documented state visibly changed, and remove superseded references from the PR. Keep unchanged evidence and its existing attachment URLs. A purely technical revision without a relevant visible change needs no new capture. Do not add a comment or image collection for every commit.

Keep one current entry per relevant combination of surface, state, theme and logical window size, with **Dark and Light** coverage of changed Qt Quick surfaces. Check regular and narrow sizes and interaction states when affected. A targeted crop with recognizable context suffices for a small local UI correction. PNG is the default for visual changes. Use a short GIF only for animation-critical changes when actual motion is essential and stills are insufficient. MP4 or WebM is an exception when GIF is unsuitable. An animated component does not automatically require a clip. For frame-critical defects, prefer targeted stills with a frame index or timestamp when available. Label any design-comparison baseline separately from current-state evidence. Unchanged captures may come from an earlier PR revision: label their actual capture revision, preserve their metadata, and verify again or recapture if their validity becomes uncertain.

Use the existing deterministic Qt Quick harness: `cargo exo-dev screenshot list` discovers fixtures, and `cargo exo-dev screenshot shot` captures a selected view. Choose a narrowly scoped `sweep` only when needed. Inspect the images, play clips and check capture metadata, including screenshot `manifest.json`, before declaring them verified. [Incremental PR evidence](docs/dev/harness-and-tracing.md#incremental-pr-evidence) defines the update rules, and the [attachment workflow](docs/dev/harness-and-tracing.md#attaching-screenshots-to-a-pull-request) shows how to upload only added or replaced media while retaining existing URLs. Commit and push checked changes first, then capture and upload evidence while the PR remains Draft. CI runs independently of evidence, and uploads need no source commit. Use a unique system-temp directory per PR/capture run. After successful upload and review, preserve required provenance in the PR and automatically clean up only this run's files when no longer needed. Retain incomplete uploads and review/retry inputs until resolved. A permanent local archive is not required. Follow the [temporary capture cleanup contract](docs/dev/harness-and-tracing.md#temporary-capture-cleanup). Upload only privacy-safe synthetic fixtures under the [repository privacy rules](AGENTS.md#visual-evidence-for-qt-quick-prs). CI artifacts expire and must not be the only reference. If required media cannot be attached, mark visual evidence pending and keep the PR in Draft. A green `qmllint` or CTest result does not replace visual inspection. For changes without visible UI impact, state why visual evidence is not applicable.

## Commit subjects and pull request descriptions

A commit is its Conventional Commits subject: `type(scope): summary`, in English and the imperative mood. The accepted types are `feat`, `fix`, `perf`, `refactor`, `docs`, `ci`, `build`, `test`, `chore` and `style`. A breaking change is marked with `!` before the colon — `refactor(engine)!: ...`.

The repository squash-merges with the pull request title alone, so a merged commit has no body at all, and the merge appends the pull request number: `fix(engine): bound the capture drains (#N)`. Everything the changelog and the release notes ever read comes from that one line. A `BREAKING CHANGE:` footer would have nowhere to survive the squash, which is why the `!` is the marking that counts.

The same subject line passes through three points, and the number belongs to exactly one of them:

| | Form | Number |
|---|---|---|
| Local commit | `type(scope): summary` | none |
| Pull request title | `type(scope): summary` | none |
| Merged subject on the target branch | `type(scope): summary (#N)` | exactly one, appended by `cargo exo-dev pr merge` |

A title that already ends in its own number is rejected, because the append would land it twice. A citation of a *different* pull request inside the summary is untouched. For example, "finish what (#M) started" remains valid.

A body on a local commit is optional and short. The pull request description carries the reasoning: what changed, why, what measured it, what a breaking change breaks and what to do about it. The changelog links to the pull request, so nothing needs saying twice.

`exo-dev check commit-policy` checks the subjects this branch adds. It applies from the commit that introduced the policy onward; history behind that point was written under different rules and is left alone. The pull request title is checked separately, by `.github/workflows/pr-policy.yml`, which is a workflow of its own so that correcting a title costs seconds rather than a full Windows build.

## Opening and merging a pull request

The `exo-dev` PR manager owns title validation, merge subjects and one-shot branch updates:

- `cargo exo-dev pr open` derives the title from the branch's newest commit subject (or takes `--subject`), validates it against the same parser the changelog cut reads, creates the pull request as a draft, reads its stored metadata back, and only then marks it ready for review. This transient draft protects metadata validation. Draft pushes can still start native Windows CI under the current workflow.
- `cargo exo-dev pr merge` builds the merged subject as `title (#N)` from the parsed title and passes it with `--subject`, so the number cannot land twice. It previews unless `--confirm --expected-head <reviewed-head-sha>` is given after explicit merge authorization. Confirmation compares the caller's reviewed head, rereads the PR's title, state, head and base identity, then submits with `--match-head-commit`. `--auto` enables auto-merge for that head while required checks finish. Its output names the head and does not claim completion.
- `cargo exo-dev pr update-branch --number <pr-number>` previews an update from that PR's actual target branch. Confirmation requires `--confirm --expected-head <head-sha> --expected-base <actual-base-sha>`. Both must be full SHAs from the current branch refs. Cached PR base metadata can lag a push, so the helper resolves the actual head and base refs on both reads before submission.

Before enabling auto-merge, verify an independent review of the current head and address its findings. Prefer the installed Claude hosted reviewer when it is available. Its `Claude Code Review` check is advisory: a completed `neutral` result alone is not acceptance. Review its findings or use the official [severity result contract](https://code.claude.com/docs/en/code-review-pull-requests#read-the-result-from-a-script), verifying the Claude App identity and exact head. If hosted review is unavailable, the coordinator must obtain an independent agent review of that same head outside the authoring context. A local assertion or a comment from the author is not independent review evidence.

The PR manager does not publish a trusted review gate, and the repository ruleset does not enforce this review policy. Until an operable trusted publisher is deployed, the coordinator owns exact-head review verification before `--auto`, monitoring the queued head, and canceling auto-merge and requalifying if that head changes. GitHub auto-merge can remain enabled after an authorized contributor pushes another commit; the activation-time SHA guard does not enforce review of future heads.

Use branch updates only for a selected candidate whose review, dependency and CI state justify the extra build. The helper updates one same-repository PR by merging its actual base, without retargeting, rebasing, force-pushing or cascading through a stack. It refuses conflicts, unknown mergeability and stale caller snapshots. Drafts or active/unknown CI require an explicitly coordinated `--acceptance-update`; this flag allows the update and is not a review approval. An up-to-date branch is a no-op. Accepted updates exit with status 2 because completion is unverified. The helper atomically records an intent before submission and transitions it to accepted only after HTTP 202. Linked worktrees share these records in the primary checkout's untracked workspace scratch directory under `pr-updates`. An in-flight, uncertain or accepted request blocks another submission for the same actual head, even if the base advances. A repeated accepted request reports its original base. An API error or interrupted worker leaves an uncertain intent rather than claiming acceptance. Only a new actual head or an explicitly diagnosed resolution reopens eligibility. Do not remove uncertain records just to retry. There is no automatic retry, polling loop or `next`-push update sweep.

GitHub's update endpoint atomically checks the expected head but has no expected-base parameter. The helper rereads both refs immediately before the request; a subsequent base push can still affect the resulting merge. Inspect the actual new head and rerun its review and required checks. Do not reuse pre-update acceptance. An API error or a receipt-write failure requires inspecting live refs before retrying.

## Stacked pull requests

Use [GitHub stacked pull requests](https://docs.github.com/en/pull-requests/get-started/about-stacked-prs) for changes that depend on one another. The bottom PR targets `next`, and each higher PR targets the head branch directly below it. This keeps reviews and diffs focused; unrelated workstreams use independent PRs against `next` and [reuse the primary checkout](docs/dev/build-and-test.md#environment-and-configuration) in sequence. Stack membership does not replace per-layer verification, review or approval.

GitHub's official CLI extension supports stacks and existing branches. Install it once, then inspect the available commands:

```powershell
gh extension install github/gh-stack
gh stack --help
```

For a new stack, `gh stack init --base next feat/foundation` starts at the development trunk, and `gh stack add feat/dependent` adds a branch on top. Keep Conventional Commits and run the normal local gates. To preserve ExoSnap's title/readback policy, create each PR through `cargo exo-dev pr open --base <lower-branch> --keep-draft` in that branch's worktree (use `next` for the bottom one). Once all PRs exist, `gh stack link --base next <bottom-pr> <next-pr> [more-prs...]` links existing PRs without replacing the local worktree layout. The `--base next` flag is essential: GitHub otherwise defaults to this repository's `main` branch. Inspect the resulting bases and compare each level; `gh stack link` may change the base of an existing PR.

Use `cargo exo-dev pr merge-stack --number <stack-number>` to preview every native stack member, its head and its exact squash subject. After approval for every listed PR and passing required checks, add `--confirm --expected-head <reviewed-top-head-sha>` to merge the stack atomically through GitHub's asynchronous merge API. The helper validates the chain, member identities and repository squash-subject defaults for every member, rechecks the snapshot, checks the caller's reviewed top head, and binds submission to that SHA. It preserves the per-PR defaults rather than sending one custom title for the group. The repository defaults must be `PR_TITLE` and `BLANK`, preserving the title-only commit contract for single-commit and multi-commit members alike. Unsupported subject defaults or membership changes during validation refuse the merge. Preview again if the stack changes before confirmation. Pending or enqueued results exit with status 2 and never claim a completed merge. GitHub still enforces branch rules. Do not bypass these guards with `gh stack merge --yes` or merge native members through the synchronous single-PR command. Independent PRs use `cargo exo-dev pr merge --confirm --expected-head <reviewed-head-sha>`.

If the bottom PR has already been squash-merged separately, the descendants may no longer be linear against `next`. Reconcile by replaying only unmerged commits onto the new base, then cascade through each dependent branch; check the old branch SHA, tree diff, conflicts and validation first. Do not blindly rebase all old ancestry or use plain force push. Published-history rewrites require explicit coordination and an exact expected SHA with `--force-with-lease`. Preserve each PR's scope, CI evidence and draft state until its own acceptance is complete.

No machine paths, private workspace references, or agent and session history in commit messages, pull request descriptions, or source comments.

## The changelog is written by the release cut

`CHANGELOG.md` is not edited in a pull request. Its `## [Unreleased]` section is assembled at the release cut by `cargo exo-dev release changelog` from the squash commits since the last version tag: the type files the entry (`feat` under Added, `fix` and `perf` under Fixed, `refactor` and anything marked `!` under Changed, `docs` under Documentation, while `ci`, `build`, `test`, `chore` and `style` produce no entry), and the subject becomes the line, linked to its pull request. The description is not copied in: the changelog is the quick read and the pull request is where the detail lives.

Two branches that both add a line to the top of the same section conflict on every second merge, which is the whole reason the file is off limits between cuts. `exo-dev check commit-policy` fails a branch that writes it; `cargo exo-dev release changelog` previews what the cut would add. The release notes are rendered from the same section by `cargo exo-dev release release-notes` through `.github/templates/release-notes.md`, so the releases page and the file cannot disagree.

## Text and path conventions

Repository text uses LF. `.gitattributes` is authoritative, and `.editorconfig` mirrors it. Preserve explicit tool-owned CRLF exceptions, including `.sln` and `.vcxproj*`. Do not normalize binary or generated assets. Keep a mechanical normalization separate from functional edits when preparing review or commits.

Use `/` in repository-relative paths, source references, CMake paths and portable serialized relative paths in JSON, reports, evidence and tooling logs. Construct paths with the language's path API (`std::filesystem::path`, `Path.Combine`, Rust `Path`/`PathBuf`, or PowerShell `Join-Path`). Convert to portable spelling only at a serialization or presentation boundary that requires it.

Preserve native Windows contracts verbatim: extended/device and named-pipe paths, UNC paths, GDI/display identifiers, registry paths and paths passed to tools or APIs requiring native syntax. A global backslash replacement is not a path conversion.

## Prose is written in long lines

Prose — pull request descriptions, `docs/`, READMEs, release notes, commit bodies where there is one — is written in long lines. Break a line where a paragraph ends or where the break carries meaning, never at a column. Text wrapped at column 80 reads as a wall everywhere it is rendered at another width, and an edit to one sentence reflows every line after it, so a one-line change arrives as a whole-paragraph diff.

Code comments follow the formatter and are not covered by this; `exo-dev check source-hygiene` owns those. This is a writing convention, not an automated gate: [Build and test](docs/dev/build-and-test.md#documentation-gate) keeps prose-style checks out of automated gates rather than sweeping the pre-existing backlog into a brittle linter.

## License

By contributing you agree that your contributions are licensed under **GPL-3.0-or-later**, the same as the project. See [LICENSE](LICENSE).
