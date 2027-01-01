import QtQuick
import QtTest

import ExoSnap.Quick.RecordPickerTestControls

TestCase {
    id: testCase

    name: "SettingsFocus"
    when: windowShown
    width: 1200
    height: 700
    visible: true

    Component {
        id: pageComponent

        SettingsPage {
            width: 860
            height: 500
            settings: recordDriver.settings
        }
    }

    function init() {
        recordDriver.setRecordingContext(false);
        recordDriver.settings.expertMode = false;
    }

    function test_expanded_target_is_revealed_after_layout() {
        const page = createTemporaryObject(pageComponent, testCase, { height: 360 });
        waitForRendering(page);
        page.focusTarget(SettingsAdapter.FramePacing);
        const section = page.sectionForFocusTarget(SettingsAdapter.FramePacing);
        verify(section.revealPacing);
        const field = section.focusControl(SettingsAdapter.FramePacing);
        tryVerify(() => {
            const y = field.mapToItem(page, 0, 0).y;
            return field.activeFocus && y >= 0 && y + field.height <= page.height;
        });
    }

    function test_deep_link_releases_focus_after_tab_data() {
        return [{ tag: "compact", width: 860 }, { tag: "wide", width: 1200 }];
    }

    function test_deep_link_releases_focus_after_tab(data) {
        const page = createTemporaryObject(pageComponent, testCase, { width: data.width });
        waitForRendering(page);
        page.focusTarget(SettingsAdapter.FrameRate);
        const field = page.sectionForFocusTarget(SettingsAdapter.FrameRate).focusControl(SettingsAdapter.FrameRate);
        tryCompare(field, "activeFocus", true);
        keyClick(Qt.Key_Tab);
        verify(!field.activeFocus);
        // A successful reveal used to retake focus on the next 150 ms retry.
        wait(320);
        verify(!field.activeFocus);
    }

    Item {
        id: otherPage
    }

    function test_a_hidden_page_cannot_take_focus() {
        const page = createTemporaryObject(pageComponent, testCase);
        waitForRendering(page);
        page.focusTarget(SettingsAdapter.FrameRate);
        page.visible = false;
        otherPage.forceActiveFocus();
        wait(320);
        verify(otherPage.activeFocus);
    }
}
