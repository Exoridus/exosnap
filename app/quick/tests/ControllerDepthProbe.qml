import QtQuick
import QtQuick3D
import ExoSnap.Controller3D

Model {
    required property ControllerState controller
    property bool exposed: false
    readonly property real pitch: -controller.cameraPitch * Math.PI / 180
    readonly property vector3d direction: Qt.vector3d(0, Math.sin(pitch), Math.cos(pitch))
    source: "#Sphere"
    // Split layouts have an open center. Follow the same control ray for both depth checks.
    position: controller.closeupCenter.plus(direction.times(exposed ? 1 : -0.45))
    scale: Qt.vector3d(0.001, 0.001, 0.001)
    materials: PrincipledMaterial {
        lighting: PrincipledMaterial.NoLighting
        baseColor: "#ff00ff"
    }
}
