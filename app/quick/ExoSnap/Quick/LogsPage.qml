import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts

// The full log surface inside the Diagnostics destination: the raw event
// stream behind the diagnostics, plus the startup trace so start-up regressions
// are visible instead of buried in log lines. Not a navigation destination of
// its own any more -- the Diagnostics workspace swaps this in over the
// overview, so the object name and every log capability stay the same.
//
// The history is diagnostics::AppLog's bounded deque, surfaced once through
// LogEntryModel and filtered by a proxy — the view holds no copy of its own.
Item {
    id: root

    required property LogsAdapter logs
    // True when hosted by the Diagnostics workspace. Kept as a property rather
    // than assumed so a future standalone use does not inherit a Back control
    // that leads nowhere.
    property bool embedded: false

    signal backRequested()

    objectName: "quickLogsPage"

    // The DestinationReady contract and a direct logs request both wait on this
    // surface existing, and the workspace focuses it once it does.
    function focusPrimary(): void {
        logView.focusPrimary();
    }

    // The log has no addressable landmarks — every row is the same kind of thing
    // and which one is interesting depends on the run — so ui.reveal has nothing
    // to answer here and says so. Its two ends are what a check actually asks
    // for, and those are ui.scrollHome / ui.scrollEnd.
    function revealAutomationTarget(name: string): int {
        return -1;
    }

    function scrollAutomationHome(): bool {
        return logView.scrollToHome();
    }

    function scrollAutomationEnd(): bool {
        return logView.scrollToEnd();
    }

    onVisibleChanged: {
        if (root.visible) {
            // first-paint / preview-live land after this page is built.
            root.logs.refreshStartupTrace();
        }
    }

    FileDialog {
        id: exportDialog

        title: qsTr("Export Log")
        fileMode: FileDialog.SaveFile
        nameFilters: [qsTr("Text files (*.txt)"), qsTr("All files (*)")]
        defaultSuffix: "txt"
        onAccepted: root.logs.exportToUrl(exportDialog.selectedFile)
    }

    FileDialog {
        id: bundleDialog

        title: qsTr("Save support bundle")
        fileMode: FileDialog.SaveFile
        nameFilters: [qsTr("Zip archives (*.zip)")]
        defaultSuffix: "zip"
        onAccepted: root.logs.createSupportBundle(bundleDialog.selectedFile)
    }

    ColumnLayout {
        spacing: ExoTheme.spacingMd
        anchors {
            fill: parent
            margins: ExoTheme.pagePadding
        }

        // The page title on the same rung as Settings, Device and Diagnostics.
        // It was a 10 px mono kicker with a hairline — the SECTION header
        // component, used as a page header — so the one nav destination whose
        // content is deliberately full-bleed also had the smallest identity of
        // the six. The startup trace further down keeps that component, which is
        // what it is for.
        RowLayout {
            spacing: ExoTheme.spacingMd
            Layout.fillWidth: true
            Layout.bottomMargin: ExoTheme.spacingXs

            ExoButton {
                objectName: "logsBackButton"

                visible: root.embedded
                text: qsTr("Back to overview")
                leadingGlyph: ExoGlyph.Back
                quiet: true
                compact: true
                onClicked: root.backRequested()
            }

            Label {
                text: root.embedded ? qsTr("Diagnostics / Logs") : qsTr("Logs")
                textFormat: Text.PlainText
                color: ExoTheme.text
                font {
                    family: ExoTheme.sansFamily
                    pixelSize: ExoTheme.fontPageTitle
                    weight: Font.DemiBold
                }
            }

            // "Showing 23 of 23 entries · All · no search" — the page's own
            // subtitle, and it used to sit in a band of its own between the
            // toolbar and the list. One line of muted text does not need a band.
            Label {
                text: root.logs.statusText
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: ExoTheme.textMuted
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignBaseline
                font {
                    family: ExoTheme.sansFamily
                    pixelSize: ExoTheme.fontSecondary
                }
            }
        }

        // A "Show in log" request temporarily overrides the severity filter and
        // the search so the requested entry cannot be hidden by whatever the
        // user had set. The banner names that state and is the one way back to
        // the previous filter; nothing is restored silently underneath it.
        Rectangle {
            id: revealBanner

            objectName: "logRevealBanner"
            visible: root.logs.revealActive
            Layout.fillWidth: true
            implicitHeight: revealBannerRow.implicitHeight + 2 * ExoTheme.spacingSm
            color: root.logs.revealMissing ? ExoTheme.warningSurface : ExoTheme.surfaceRaised
            border.width: 1
            border.color: root.logs.revealMissing ? ExoTheme.warning : ExoTheme.line
            radius: ExoTheme.radiusSm

            RowLayout {
                id: revealBannerRow

                anchors {
                    fill: parent
                    margins: ExoTheme.spacingSm
                }
                spacing: ExoTheme.spacingSm

                Label {
                    objectName: "logRevealMessage"
                    text: root.logs.revealMissing
                          ? qsTr("This entry is no longer in the current log buffer.")
                          : qsTr("Showing the log entry for \"%1\".").arg(root.logs.revealEntryId)
                    textFormat: Text.PlainText
                    wrapMode: Text.WordWrap
                    color: ExoTheme.text
                    Layout.fillWidth: true
                    font {
                        family: ExoTheme.sansFamily
                        pixelSize: ExoTheme.fontSecondary
                    }
                }

                ExoButton {
                    objectName: "logRevealClearButton"

                    text: qsTr("Restore previous filter")
                    quiet: true
                    compact: true
                    onClicked: root.logs.clearReveal()
                }
            }
        }

        // Toolbar. Left: severity segments, search, auto-scroll. Right: the three
        // file actions. The two clusters wrap independently so the narrow window
        // never squeezes the search field to nothing.
        GridLayout {
            columns: root.width >= 900 ? 2 : 1
            columnSpacing: ExoTheme.spacingLg
            rowSpacing: ExoTheme.spacingSm
            Layout.fillWidth: true

            RowLayout {
                spacing: ExoTheme.spacingSm
                Layout.fillWidth: true

                ExoSegmentedControl {
                    options: [qsTr("All"), qsTr("Info"), qsTr("Issues")]
                    currentIndex: root.logs.severityFilter
                    Accessible.name: qsTr("Severity filter")
                    onSelected: function (index) {
                        root.logs.severityFilter = index;
                    }
                }

                ExoSearchField {
                    id: logSearchField

                    objectName: "logSearch"
                    placeholderText: qsTr("Search category or message")
                    Layout.fillWidth: true
                    Layout.minimumWidth: 120
                    onSearchEdited: function (query) {
                        root.logs.searchQuery = query;
                    }

                    // The adapter can set the query itself -- a "Show in log"
                    // reveal and its restore both do. Imperative sync rather
                    // than a binding, so the user's own typing is not fighting
                    // a binding for ownership of the field's text.
                    // A first reveal sets the filter before this lazy page exists.
                    Component.onCompleted: logSearchField.text = root.logs.searchQuery
                    Connections {
                        target: root.logs

                        function onSearchQueryChanged(): void {
                            if (logSearchField.text !== root.logs.searchQuery)
                                logSearchField.text = root.logs.searchQuery;
                        }
                    }
                }

                ExoCheckBox {
                    text: qsTr("Auto-scroll")
                    checked: root.logs.autoScroll
                    onToggledByUser: function (value) {
                        root.logs.autoScroll = value;
                    }
                }
            }

            RowLayout {
                spacing: ExoTheme.spacingSm
                Layout.alignment: root.width >= 900 ? Qt.AlignRight : Qt.AlignLeft

                // All three chromed. Quiet, they rendered as three text runs in a
                // toolbar that already contains a segmented control, a search
                // field and a checkbox — the only three items up there that did
                // not look like controls were the three that write to the
                // clipboard and to disk.
                ExoButton {
                    text: qsTr("Copy")
                    leadingGlyph: ExoGlyph.Copy
                    enabled: root.logs.canCopy
                    onClicked: root.logs.copyVisible()
                }

                ExoButton {
                    text: qsTr("Export…")
                    leadingGlyph: ExoGlyph.Folder
                    enabled: root.logs.canExport
                    onClicked: exportDialog.open()
                }

                ExoButton {
                    text: qsTr("Create support bundle")
                    leadingGlyph: ExoGlyph.Folder
                    Accessible.description: qsTr("Create a diagnostic package to share with support")
                    onClicked: bundleDialog.open()
                }
            }
        }

        ExoLogView {
            id: logView

            model: root.logs.model
            autoScroll: root.logs.autoScroll
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 180
            onCopyRequested: function (firstSequence, lastSequence) {
                root.logs.copySequenceRange(firstSequence, lastSequence);
            }
            onCopyAllRequested: root.logs.copyVisible()
        }

        RowLayout {
            spacing: ExoTheme.spacingXs
            Layout.fillWidth: true

            Label {
                text: qsTr("Full session logs are written to")
                textFormat: Text.PlainText
                color: ExoTheme.textMuted
                font {
                    family: ExoTheme.sansFamily
                    pixelSize: ExoTheme.fontCaption
                }
            }

            AbstractButton {
                id: folderLink

                implicitHeight: 16
                implicitWidth: folderLabel.implicitWidth
                hoverEnabled: true
                // QCR-503: a bare AbstractButton takes no focus, so this link
                // was mouse-only. QCR-509: the tooltip is the log FILE path
                // while the label shows the FOLDER, so it is the only place
                // that fact appears — it now rides on the accessible
                // description and appears on keyboard focus as well as hover.
                focusPolicy: Qt.StrongFocus
                Accessible.role: Accessible.Link
                Accessible.name: qsTr("Open the log folder")
                Accessible.description: root.logs.logFilePath
                ToolTip.text: root.logs.logFilePath
                ToolTip.visible: (folderLink.hovered || folderLink.visualFocus) && root.logs.logFilePath !== ""
                ToolTip.delay: 400
                onClicked: root.logs.openLogFolder()

                background: Rectangle {
                    color: "transparent"
                    border.width: folderLink.visualFocus ? ExoTheme.focusRingWidth : 0
                    border.color: ExoTheme.text
                    radius: ExoTheme.radiusXs
                }

                contentItem: Label {
                    id: folderLabel

                    text: root.logs.logFolderPath + "."
                    textFormat: Text.PlainText
                    elide: Text.ElideMiddle
                    color: folderLink.hovered ? ExoTheme.text : ExoTheme.textSecondary
                    font {
                        family: ExoTheme.monoFamily
                        pixelSize: ExoTheme.fontCaption
                        underline: true
                    }
                }
            }

            Item {
                Layout.fillWidth: true
            }
        }

        DiagnosticsSectionHeader {
            title: qsTr("STARTUP")
            Layout.fillWidth: true
        }

        Label {
            text: qsTr("No startup milestones have been recorded yet.")
            textFormat: Text.PlainText
            visible: root.logs.startupTrace.length === 0
            color: ExoTheme.textMuted
            Layout.fillWidth: true
            font {
                family: ExoTheme.sansFamily
                pixelSize: ExoTheme.fontCaption
            }
        }

        // Bounded height: the milestone list scrolls inside the card rather than
        // pushing the log surface off the page once it outgrows the space.
        ExoScrollView {
            id: startupScroll
            objectName: "quickStartupTraceScroll"

            reserveScrollBarGutters: true

            contentWidth: availableWidth
            clip: true
            visible: root.logs.startupTrace.length > 0
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(150, startupTable.implicitHeight)

            ExoKeyValueTable {
                id: startupTable

                width: startupScroll.availableWidth
                rows: root.logs.startupTrace
                valueKey: "elapsed"
                valueRightAligned: true
            }
        }
    }
}
