// Delegates below reach the card's `root` id; Bound makes that an explicit,
// compile-checked capture instead of a dynamic scope lookup.
pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts

ExoCard {
    id: root

    required property SettingsAdapter settings
    required property bool stacked

    title: qsTr("Hotkeys")

    Repeater {
        // The adapter publishes a new list in fixed action order after every
        // edit. Keep the field and its clear button alive across that refresh.
        model: root.settings.hotkeyRows.length

        ExoSettingRow {
            id: hotkeyRow

            required property int index
            readonly property var actionRow: root.settings.hotkeyRows[hotkeyRow.index]

            label: hotkeyRow.actionRow.label
            stacked: root.stacked
            controlWidth: 240
            Layout.fillWidth: true

            HotkeyCaptureField {
                id: shortcutField

                readonly property bool erred: root.settings.hotkeyErrorAction === hotkeyRow.actionRow.action

                keys: hotkeyRow.actionRow.keys
                bindingText: hotkeyRow.actionRow.binding
                errorText: shortcutField.erred ? root.settings.hotkeyErrorText : ""
                errorKeys: shortcutField.erred ? root.settings.hotkeyErrorKeys : []
                modifierNames: root.settings.hotkeyModifierNames
                enabled: !root.settings.controlsLocked
                Layout.fillWidth: true
                Accessible.name: qsTr("Shortcut for %1").arg(hotkeyRow.actionRow.label)
                clearAccessibleName: shortcutField.erred ? qsTr("Discard this combination") : qsTr("Clear shortcut for %1").arg(hotkeyRow.actionRow.label)
                onCaptureStarted: root.settings.beginHotkeyCapture(hotkeyRow.actionRow.action)
                onCaptureCancelled: root.settings.cancelHotkeyCapture()
                onCaptured: (key, modifiers) => root.settings.commitHotkeyCapture(key, modifiers)
                onCleared: root.settings.clearHotkey(hotkeyRow.actionRow.action)
                onErrorDismissed: root.settings.dismissHotkeyError()
            }
        }
    }
}
