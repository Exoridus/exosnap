# Configuration and persistence

This document owns model/store boundaries, validation, identity and compatibility on load. [Product behavior](../product-spec.md#3-recording-defaults-and-profiles) owns preset interactions and settings semantics.

## Authorities

The live recording configuration is the active state and is persisted continuously. A named preset is a snapshot for comparison and application, not an unsaved project. The registry owns stable preset IDs, reserved built-ins, case-folded name uniqueness and valid selection. QML neither serializes a preset nor repairs registry identity.

Recording configuration uses a human-readable TOML store. Application preferences use `settings.ini`. Recording history, recovery records, session reports and update transaction documents have their own owners and lifetimes; they are not extra settings backends. A local storage format being JSON does not make its schema interchangeable with another file's.

The serialized recording configuration can carry environment/target fields for restoring the **live state**. Applying or comparing a named preset deliberately excludes capture identity, bit depth and HDR environment state where the product's preserve-environment policy applies. Do not confuse fields supported by the common serializer with fields a preset is allowed to override. H.264's required depth clamp remains a compatibility rule.

## Edit and save flow

`SettingsAdapter` holds the editable view and delegates changes to `ReconcileContainerCodecs` and `SanitizePresetConfig`. `QuickApplication` propagates the accepted value into the coordinator and store. A snapshot crosses the preparation thread boundary; the recording worker never reads a partly edited UI model.

Unknown or invalid field values follow the store's explicit repair policy. Supported schema transitions use their targeted migrations. A damaged preset entry is repaired or dropped without automatically discarding all surviving entries. A repair that loses meaningful data is reported; a mere schema version transition need not create a warning. Pre-1.0 does not imply every load performs a destructive reset or that backward compatibility is guaranteed.

Atomic save uses a temporary sibling and commit/rename. A failed save is a reported outcome, not an ignored boolean. Imports and exports use the same serialization/validation rules instead of a second partial format. Import name collisions receive a suffix; built-in names remain reserved.

`settings.ini` load distinguishes absence, successful read and an existing unreadable file. Language selection and application startup use one snapshot. A failed read discards partial preferences, including network consent. Automatic housekeeping must not overwrite an unreadable file with defaults. The first explicit user change may move the unreadable file aside to `settings.ini.corrupt` and write a fresh state. If preservation fails, incidental writes stay blocked and the next explicit edit can retry. Window geometry or a one-time startup flag is not such consent.

## Editable projects

The editor owns user-selected `.exoproj` documents and its separate local recovery directory. Timeline content and source bindings do not belong to recording presets, the history database or editor layout preferences. See [editable projects](edit-and-export.md#editable-projects) for the file, revision, recovery and media identity contracts.

## Visual configuration

`RecordingPresetConfig::visual_scene` is the sole editable authority for visual sources and ordered scene items. Webcam and gamepad settings are typed projections for existing callers. Descriptor edits update the scene through pure codecs; provider state and availability never become a second saved configuration. Node operations are host-owned pure edits on one item: moving it to the front or back renumbers every item's `order` densely in the current stable stacking order, hiding sets its `output_visible`, and removal deletes the item and disables its source when no item references it any longer. The host addresses a source without items with a null item ID; projecting it reports default presentation and editing it creates one new item on top. Source and item IDs survive save/load and native imports. Legacy conversion chooses one identity mapping per document or import transaction so an unchanged selected preset still matches live state.

Schema 27 stores the visual contract alongside the existing recording fields. Supported legacy webcam and gamepad fields migrate into source settings and item properties. Unknown types, settings versions and fields remain round-trippable but inactive. An unsupported whole visual contract is read-only and starts no visual providers. Invalid supported settings fail validation instead of being silently replaced. Read-only documents retain their original data.

Settings actions carry the current source/item identity and edit scope. Device choices are cached discovery snapshots; stale or unavailable choices cannot be submitted as new selections. Runtime actions also require the current incarnation. Switching between active-recording and next-recording editing invalidates old controls before rebinding them.

Save validates before replacement, holds the store lock and verifies that the existing bytes have not changed before committing the atomic write. A migration backup preserves the previous document. Unknown data is merged into the serialized supported fields without restoring deliberately removed known controls or sources.

## Display identity

Saved displays carry a composite `StableDisplayId`: device path, EDID vendor/product, optional serial, and fallback/display labels. Restoration first considers a unique exact connector only when every saved vendor, product and serial fact remains available and equal. Indistinguishable same-model panels without a saved serial, duplicate serial identities and duplicate connector records remain unresolved. A reused connector with contradictory panel facts cannot hide an unambiguous matching model/serial at another connector. A known serial never falls back to a model-only match. Without a saved serial, an unambiguous model and the saved friendly label can match. GDI-name fallback requires a unique name and a saved identity without connector, vendor, product or serial facts.

This is stronger than persisting `DISPLAYn`, but it is not a universal physical-panel identity guarantee. A single serial-less replacement of the same model cannot be distinguished from the original panel using these facts. Legacy connector-only and GDI-only records retain their documented weaker fallback. Unresolved saved identities require explicit source selection rather than guessing. These rules qualify saved-identity restoration; live capture and retained runtime monitor handles have their own lifetime contracts and require native topology qualification.

Regions store normalized coordinates relative to their anchor display's **physical** rectangle. Restoring recomputes and clamps the physical-pixel crop for the current anchor. Normalizing against Qt logical geometry would fail at mixed DPI. A missing anchor does not place a stale absolute rectangle on some other monitor. Resolution changes intentionally restore proportionally rather than pixel-exactly.

Native enumeration is done at selection/discovery boundaries and cached. Dirty comparison and save getters must not perform a fresh DXGI/DisplayConfig enumeration on each call.

## Reactive device discovery

Audio, webcam and display notifiers deliver typed snapshots. Native callbacks marshal to the owner thread, and a debounce coalesces event bursts before enumeration/comparison. Availability is not user intent: a missing device remains an unavailable selection with its stored identity intact and must not emit a settings edit or dirty a preset.

An unresolved saved display can be restored when it returns, unless the user deliberately chose another source. A semantic default microphone remains the semantic default rather than being rewritten as today's physical endpoint. Engine mid-recording loss is handled by its source HRESULT/timing path, not by turning an idle UI snapshot into a second runtime loss detector.

## Other identity and local state

Hotkey storage distinguishes never-configured from deliberately cleared. A sentinel preserves an unset binding across launches instead of reintroducing the default. Startup conflicts can clear a binding; user-chosen losses are reported, while an unavailable shipped default can be logged without a first-run alarm.

The UI-language preference uses stable tokens system, en and de. Translation is installed before product UI construction in both executables. The compiled German QM catalogue is embedded in each executable, including the separately staged updater. English source strings are the fallback. Changing the persisted preference does not replace the running translator. The app passes its effective language to the updater through the presentation-only --ui-language argument; language is not part of the signed handoff or update authorization.

Appearance is a pair of appearance/accent preferences, migrated by defined mappings. Unknown input has a deterministic default. Session-only state, including in-depth diagnostics and verification reinstall, is not saved as a setting. Update-check results also belong to a channel/request generation and are invalidated when the channel changes.

Tooling can isolate configuration and recording output through explicit environment overrides. These overrides are not written back into user settings and are not evidence that ordinary launches use temporary storage.

## Implementation and tests

See [preset model](../../app/models/RecordingPreset.h), [preset store](../../app/settings/RecordingPresetStore.cpp), [application store](../../app/settings/AppSettingsStore.h), [display identity](../../app/models/StableDisplayId.h), [hotkeys](../../app/services/GlobalHotkeyService.cpp), and their [application tests](../../app/tests). Persisted schema versions and field-by-field migration code remain the authority for exact file compatibility.
