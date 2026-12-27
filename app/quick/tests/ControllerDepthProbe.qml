import QtQuick
import QtQuick3D
import ExoSnap.Controller3D

Model {
    required property ControllerState controller
    required property bool ghost
    property bool exposed: false
    readonly property real pitch: -controller.cameraPitch * Math.PI / 180
    readonly property vector3d direction: Qt.vector3d(0, Math.sin(pitch), Math.cos(pitch))
    // Ghost only occludes behind a control. Move along the same orthographic ray for the positive check.
    readonly property vector3d anchor: ghost ? controller.closeupCenter : Qt.vector3d(0.15, 0.05, 0)
    source: "#Sphere"
    position: anchor.plus(direction.times(exposed ? 1 : -0.45))
    scale: Qt.vector3d(0.001, 0.001, 0.001)
    materials: PrincipledMaterial {
        lighting: PrincipledMaterial.NoLighting
        baseColor: "#ff00ff"
    }
}
