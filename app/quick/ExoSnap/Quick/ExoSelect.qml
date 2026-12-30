import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts

// Dropdown over an adapter-built option list. Each entry carries the
// capability owner's own `selectable` verdict and `reason`, so an unavailable
// option stays visible and explains itself instead of silently disappearing.
ComboBox {
    id: root

    required property var options
    required property var value

    // Shown instead of blank text when nothing in `options` matches `value` --
    // an empty list (nothing detected) and a value with no matching entry
    // (nothing pinned yet) both land on resolvedIndex === -1, and the control
    // must always display something rather than going empty.
    property string placeholderText: qsTr("(none selected)")

    // A small neutral dot after the current value, explained by `markTip` on
    // hover: "this choice has been changed since", the convention of an
    // editor's modified-file marker. Neutral on purpose -- it reports a state,
    // not a problem.
    property bool marked: false
    property string markTip: ""

    // Why the current value is not accepted, or empty when it is. Shown as a
    // red frame and a warning mark inside the field, with the text as tooltip
    // on hover and keyboard focus and as the accessible description -- so an
    // error never adds a line under the row or moves the page.
    property string errorText: ""
    readonly property bool hasError: root.errorText !== ""

    // ComboBox.indexOfValue() is a plain call, so a binding on it never
    // re-evaluates when `options` is replaced -- the adapter rebuilds its option
    // lists on every edit, which would leave the control permanently blank.
    // Resolving the index over both inputs keeps the binding correct.
    readonly property int resolvedIndex: {
        const entries = root.options;
        if (entries === undefined || entries === null) {
            return -1;
        }
        for (let i = 0; i < entries.length; ++i) {
            if (entries[i].value === root.value) {
                return i;
            }
        }
        return -1;
    }

    signal valueActivated(var value)

    implicitHeight: ExoTheme.controlHeight
    // Deliberately not the width of the longest label: a select fills the
    // column it is placed in and elides, so every dropdown on a page lines up
    // at the same width instead of each one growing to its own text.
    implicitWidth: 96
    model: root.options
    textRole: "label"
    valueRole: "value"
    currentIndex: root.resolvedIndex
    focusPolicy: Qt.StrongFocus
    hoverEnabled: true

    HoverHandler {
        cursorShape: root.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
    }

    ToolTip.visible: !root.popup.visible && (root.hasError ? root.hovered || root.visualFocus
                                                           : root.marked && root.markTip !== "" && root.hovered)
    ToolTip.text: root.hasError ? root.errorText : root.markTip
    ToolTip.delay: root.hasError ? 200 : 400
    Accessible.description: root.errorText

    contentItem: Label {
        id: valueLabel

        text: root.currentIndex === -1 ? root.placeholderText : root.displayText
        textFormat: Text.PlainText
        elide: Text.ElideRight
        verticalAlignment: Text.AlignVCenter
        // A locked select still states its current value on a readable rung:
        // the chevron and the control's fill carry "not changeable" on their
        // own. Only the empty selection stays on the disabled rung, because
        // there is no value to read there.
        color: root.currentIndex === -1 ? ExoTheme.textDim
             : root.enabled ? ExoTheme.text : ExoTheme.textSecondary
        leftPadding: ExoTheme.spacingMd
        // The mark needs its own room, so a long value elides before it rather
        // than under it.
        rightPadding: root.indicator.width + ExoTheme.spacingMd + (root.marked ? 6 + 2 * ExoTheme.spacingXs : 0)
                      + (root.hasError ? 16 + ExoTheme.spacingSm : 0)
        font {
            family: ExoTheme.sansFamily
            pixelSize: ExoTheme.fontBody
            italic: root.currentIndex === -1
        }

        Rectangle {
            visible: root.marked
            width: 6
            height: 6
            radius: 3
            color: ExoTheme.textSecondary
            x: valueLabel.leftPadding
               + Math.min(valueLabel.contentWidth, valueLabel.width - valueLabel.leftPadding - valueLabel.rightPadding)
               + ExoTheme.spacingXs
            anchors.verticalCenter: parent.verticalCenter
        }
    }

    // The Basic style's own indicator is a DOUBLE arrow, which reads as a spinner
    // rather than a list. One chevron, pointing the way the popup opens, and
    // flipped while it is open so the control says what dismissing it will do.
    indicator: ExoChevron {
        x: root.width - width - ExoTheme.spacingMd
        y: root.topPadding + (root.availableHeight - height) / 2
        direction: root.popup.visible ? 180 : 0
        tone: !root.enabled ? ExoTheme.textDim
                            : root.popup.visible || root.hovered ? ExoTheme.text : ExoTheme.textMuted

        Behavior on rotation {
            NumberAnimation {
                duration: ExoTheme.animFast
                easing.type: Easing.OutCubic
            }
        }
    }

    background: Rectangle {
        color: !root.enabled ? ExoTheme.surface
                             : root.popup.visible || root.hovered ? ExoTheme.hoverTint(ExoTheme.surfaceRaised)
                                                                  : ExoTheme.surfaceRaised
        border.width: 1
        border.color: root.hasError ? ExoTheme.error
                    : root.visualFocus || root.popup.visible ? ExoTheme.accent : ExoTheme.line
        radius: ExoTheme.radiusSm

        ExoFieldErrorMark {
            visible: root.hasError
            x: root.indicator.x - width - ExoTheme.spacingSm
            anchors.verticalCenter: parent.verticalCenter
        }
    }

    delegate: ItemDelegate {
        id: optionDelegate

        required property var model

        width: ListView.view.width
        implicitHeight: Math.max(ExoTheme.controlHeight, contentItem.implicitHeight + topPadding + bottomPadding)
        enabled: optionDelegate.model.selectable
        highlighted: optionDelegate.ListView.isCurrentItem

        HoverHandler {
            cursorShape: optionDelegate.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
        }

        contentItem: ColumnLayout {
            spacing: ExoTheme.spacingXs

            Label {
                text: optionDelegate.model.label
                textFormat: Text.PlainText
                wrapMode: Text.WordWrap
                color: optionDelegate.enabled ? ExoTheme.text : ExoTheme.textSecondary
                Layout.fillWidth: true
                font {
                    family: ExoTheme.sansFamily
                    pixelSize: ExoTheme.fontBody
                }
            }

            Label {
                objectName: "selectOptionReason"
                text: optionDelegate.model.reason ?? ""
                textFormat: Text.PlainText
                wrapMode: Text.WordWrap
                visible: !optionDelegate.enabled && text !== ""
                color: ExoTheme.textMuted
                Layout.fillWidth: true
                font {
                    family: ExoTheme.sansFamily
                    pixelSize: ExoTheme.fontCaption
                }
            }
        }

        background: Rectangle {
            color: ExoTheme.surfaceHover
            visible: optionDelegate.highlighted || optionDelegate.hovered
            opacity: optionDelegate.highlighted ? 1.0 : 0.55
        }

        Accessible.description: optionDelegate.model.reason ?? ""
        ToolTip.visible: optionDelegate.hovered && (optionDelegate.model.reason ?? "") !== ""
        ToolTip.text: optionDelegate.model.reason ?? ""
    }

    function stepSelectable(direction: int): void {
        const entries = root.options || [];
        const current = root.resolvedIndex;
        const start = current < 0 ? (direction > 0 ? 0 : entries.length - 1) : current + direction;
        for (let index = start; index >= 0 && index < entries.length; index += direction) {
            if (entries[index].selectable) {
                root.valueActivated(entries[index].value);
                return;
            }
        }
    }

    Keys.onPressed: event => {
        if (!root.popup.visible && event.modifiers === Qt.NoModifier &&
            (event.key === Qt.Key_Down || event.key === Qt.Key_Up)) {
            root.stepSelectable(event.key === Qt.Key_Down ? 1 : -1);
            event.accepted = true;
            return;
        }
        if (!root.popup.visible || (event.key !== Qt.Key_PageDown && event.key !== Qt.Key_PageUp))
            return;
        const list = root.popup.contentItem;
        const delta = event.key === Qt.Key_PageDown ? list.height : -list.height;
        list.contentY = Math.max(0, Math.min(Math.max(0, list.contentHeight - list.height), list.contentY + delta));
        event.accepted = true;
    }

    popup: Popup {
        y: root.height
        width: Math.min(Math.max(root.width, 360), (Overlay.overlay ? Overlay.overlay.width : root.width) - 2 * ExoTheme.spacingMd)
        margins: ExoTheme.spacingMd
        implicitHeight: Math.min(contentItem.implicitHeight, 280)
        padding: 1

        contentItem: ListView {
            clip: true
            implicitHeight: contentHeight
            model: root.delegateModel
            currentIndex: root.highlightedIndex

            ScrollIndicator.vertical: ScrollIndicator {}
        }

        background: Rectangle {
            color: ExoTheme.surfaceRaised
            border.width: 1
            border.color: ExoTheme.lineStrong
            radius: ExoTheme.radiusSm
        }
    }

    function restoreIndexBinding(): void {
        root.currentIndex = Qt.binding(() => root.resolvedIndex);
    }

    // ComboBox can select row zero when an empty model refills even if the
    // resolved index remains -1. No resolvedIndexChanged fires in that case.
    onModelChanged: {
        if (root.currentIndex !== root.resolvedIndex)
            root.restoreIndexBinding();
    }

    onActivated: index => {
        const option = root.options[index];
        root.restoreIndexBinding();
        if (option && option.selectable)
            root.valueActivated(option.value);
    }
}
