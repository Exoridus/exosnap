#include "ControllerMechanics.h"
#include "ControllerModel.h"
#include "ControllerState.h"
#include "models/GamepadOverlaySettings.h"

#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <string>
#include <utility>

using namespace exosnap::quick;
using namespace exosnap::gamepad;

namespace {
ControlValue Active(float x, float y = 0) {
    return {ControlStatus::Active, x, y};
}

const QString kPacks = QStringLiteral(EXOSNAP_GAMEPAD_ASSET_DIR "/controllers/");

QGuiApplication& App() {
    static int argc = 1;
    static char name[] = "controller3d-tests";
    static char* argv[]{name, nullptr};
    static QGuiApplication application(argc, argv);
    return application;
}

void Append(QByteArray& bytes, uint32_t value) {
    bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

QByteArray Glb(const QJsonObject& json, const QByteArray& bin) {
    auto text = QJsonDocument(json).toJson(QJsonDocument::Compact);
    while (text.size() % 4 != 0)
        text.append(' ');
    auto payload = bin;
    while (payload.size() % 4 != 0)
        payload.append('\0');
    QByteArray glb;
    Append(glb, 0x46546C67);
    Append(glb, 2);
    Append(glb, static_cast<uint32_t>(28 + text.size() + payload.size()));
    Append(glb, static_cast<uint32_t>(text.size()));
    Append(glb, 0x4E4F534A);
    glb += text;
    Append(glb, static_cast<uint32_t>(payload.size()));
    Append(glb, 0x004E4942);
    glb += payload;
    return glb;
}

// One triangle: float3 positions and normals, then three uint16 indices.
struct Triangle {
    QJsonObject json;
    QByteArray bin;
};

Triangle MakeTriangle() {
    const float positions[]{0, 0, 0, 1, 0, 0, 0, 1, 0};
    const float normals[]{0, 0, 1, 0, 0, 1, 0, 0, 1};
    const uint16_t indices[]{0, 1, 2, 0};
    Triangle triangle;
    triangle.bin.append(reinterpret_cast<const char*>(positions), sizeof(positions));
    triangle.bin.append(reinterpret_cast<const char*>(normals), sizeof(normals));
    triangle.bin.append(reinterpret_cast<const char*>(indices), sizeof(indices));
    const auto json = QStringLiteral(R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],
        "nodes":[{"name":"root","children":[1]},{"name":"part","translation":[0,1,0],"mesh":0}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1},"indices":2,"material":0}]}],
        "materials":[{"pbrMetallicRoughness":{"baseColorFactor":[1,0,0,1]}}],
        "buffers":[{"byteLength":80}],
        "bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":36},
                       {"buffer":0,"byteOffset":72,"byteLength":6}],
        "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"},
                     {"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},
                     {"bufferView":2,"componentType":5123,"count":3,"type":"SCALAR"}]})");
    triangle.json = QJsonDocument::fromJson(json.toUtf8()).object();
    return triangle;
}

std::shared_ptr<const ControllerModel> LoadPack(const QString& id) {
    QStringList warnings;
    QString error;
    auto model = LoadControllerModel(QStringLiteral(":/gamepad/controllers/") + id, warnings, error);
    EXPECT_TRUE(model) << id.toStdString() << ": " << error.toStdString();
    EXPECT_TRUE(warnings.isEmpty()) << id.toStdString() << ": " << warnings.join(QStringLiteral("; ")).toStdString();
    return model;
}

std::vector<ControllerPartModel::Row> RowsFor(const ControllerState& state, const QString& node) {
    std::vector<ControllerPartModel::Row> result;
    const auto& nodes = state.Model().nodes;
    for (const auto& row : state.Parts().Rows())
        for (int index = row.node; index >= 0; index = nodes[static_cast<size_t>(index)].parent)
            if (nodes[static_cast<size_t>(index)].name == node) {
                result.push_back(row);
                break;
            }
    return result;
}

GamepadReading ConnectedDualSense() {
    GamepadReading reading;
    reading.capture_100ns = 10;
    reading.device.vendor_id = 0x054C;
    reading.device.product_id = 0x0CE6;
    reading.device.layout = LayoutKind::DualSense;
    reading.state.controls_normalized = true;
    for (auto& control : reading.state.controls)
        control = {ControlStatus::Released, 0, 0};
    return reading;
}
} // namespace

TEST(Controller3D, RadialResponseDoesNotApplyThe2DDeadzone) {
    EXPECT_FLOAT_EQ(PoseStick(Active(.05F), {}).amount, 0);
    EXPECT_NEAR(PoseStick(Active(.06F), {}).amount, 1.0F / 90, .000001F);
    EXPECT_NEAR(PoseStick(Active(.50F), {}).amount, .5F, .000001F);
    EXPECT_FLOAT_EQ(PoseStick(Active(.95F), {}).amount, 1);
    EXPECT_FLOAT_EQ(PoseStick(Active(1, 1), {}).amount, 1);
}

TEST(Controller3D, CardinalAndDiagonalHaveEqualTiltAndNativeYPointsForward) {
    const auto cardinal = PoseStick(Active(1), {}).rotation.rotatedVector({0, 1, 0});
    const auto diagonal = PoseStick(Active(1, 1), {}).rotation.rotatedVector({0, 1, 0});
    const auto up = PoseStick(Active(0, 1), {}).rotation.rotatedVector({0, 1, 0});
    EXPECT_NEAR(cardinal.y(), .9702957F, .000001F);
    EXPECT_NEAR(cardinal.x(), .2419219F, .000001F);
    EXPECT_NEAR(diagonal.y(), cardinal.y(), .000001F);
    EXPECT_NEAR(diagonal.x(), -diagonal.z(), .000001F);
    EXPECT_LT(up.z(), 0);
}

TEST(Controller3D, ClickIsIndependentAndTravelsAlongTiltedLocalAxis) {
    const auto pose = PoseStick(Active(1), Active(1));
    EXPECT_FLOAT_EQ(pose.click, .008F);
    const auto travel = pose.rotation.rotatedVector({0, -pose.click, 0});
    EXPECT_LT(travel.x(), 0);
    EXPECT_NEAR(travel.length(), .008F, .000001F);
    EXPECT_TRUE(PoseStick({}, Active(1)).rotation.isIdentity());
}

TEST(Controller3D, InvalidAndUnavailableValuesDriveNeutralTransforms) {
    for (const auto status : {ControlStatus::Unsupported, ControlStatus::Unavailable}) {
        const auto pose = PoseStick({status, 1, 1}, {status, 1, 0});
        EXPECT_TRUE(pose.rotation.isIdentity());
        EXPECT_EQ(pose.click, 0);
    }
    EXPECT_TRUE(PoseStick(Active(std::numeric_limits<float>::quiet_NaN()), {}).rotation.isIdentity());
    EXPECT_TRUE(PoseStick(Active(0, std::numeric_limits<float>::infinity()), {}).rotation.isIdentity());
    EXPECT_TRUE(std::isfinite(PoseStick(Active(std::numeric_limits<float>::max(), 1), {}).rotation.scalar()));
}

TEST(Controller3D, DisconnectAndNullMappingClearHeldControlsWithoutErasingStatus) {
    GamepadReading reading;
    reading.state.controls_normalized = true;
    reading.state.controls[static_cast<size_t>(Control::LeftStick)] = Active(.06F, .02F);
    auto value = ReadPilotControl(reading, Control::LeftStick, true);
    EXPECT_FLOAT_EQ(value.x, .06F);
    EXPECT_FLOAT_EQ(value.y, .02F);
    EXPECT_GT(PoseStick(value, {}).amount, 0);
    EXPECT_EQ(ReadPilotControl(reading, Control::LeftStick, false).status, ControlStatus::Unsupported);
    reading.connected = false;
    value = ReadPilotControl(reading, Control::LeftStick, true);
    EXPECT_EQ(value.status, ControlStatus::Unavailable);
    EXPECT_EQ(value.x, 0);
    EXPECT_EQ(ReadPilotControl(std::nullopt, Control::LeftStick, true).status, ControlStatus::Unavailable);
}

TEST(Controller3D, GlbReaderAcceptsTheStrictSubsetAndConvertsLinearColor) {
    QString error;
    const auto triangle = MakeTriangle();
    const auto model = ParseControllerGlb(Glb(triangle.json, triangle.bin), error);
    ASSERT_TRUE(model) << error.toStdString();
    ASSERT_EQ(model->nodes.size(), 2u);
    EXPECT_EQ(model->nodes[1].parent, 0);
    EXPECT_EQ(model->nodes[1].translation, QVector3D(0, 1, 0));
    ASSERT_EQ(model->meshes.size(), 1u);
    EXPECT_EQ(model->meshes[0].indices.size(), 3 * static_cast<qsizetype>(sizeof(uint32_t)));
    EXPECT_EQ(model->meshes[0].maximum, QVector3D(1, 1, 0));
    EXPECT_EQ(model->meshes[0].color, QColor::fromRgbF(1, 0, 0));
}

TEST(Controller3D, GlbReaderRejectsCorruptOrUnsupportedModels) {
    const auto triangle = MakeTriangle();
    const auto rejects = [&](const QByteArray& glb, const char* what) {
        QString error;
        EXPECT_FALSE(ParseControllerGlb(glb, error)) << what;
        EXPECT_FALSE(error.isEmpty()) << what;
    };
    const auto valid = Glb(triangle.json, triangle.bin);
    rejects(valid.left(valid.size() - 4), "truncated");
    rejects(QByteArray(valid).replace(0, 4, "glTX"), "magic");
    const auto edit = [&](auto change) {
        auto json = triangle.json;
        change(json);
        return Glb(json, triangle.bin);
    };
    rejects(edit([](QJsonObject& json) { json["extensionsRequired"] = QJsonArray{"KHR_draco_mesh_compression"}; }),
            "required extension");
    rejects(edit([](QJsonObject& json) {
                auto accessors = json["accessors"].toArray();
                auto positions = accessors[0].toObject();
                positions["count"] = 4;
                accessors[0] = positions;
                json["accessors"] = accessors;
            }),
            "accessor beyond view");
    rejects(edit([](QJsonObject& json) {
                auto nodes = json["nodes"].toArray();
                auto part = nodes[1].toObject();
                part["scale"] = QJsonArray{1, 2, 1};
                nodes[1] = part;
                json["nodes"] = nodes;
            }),
            "non-uniform scale");
    rejects(edit([](QJsonObject& json) {
                auto nodes = json["nodes"].toArray();
                auto part = nodes[1].toObject();
                part["children"] = QJsonArray{0};
                nodes[1] = part;
                json["nodes"] = nodes;
            }),
            "cycle");
    auto bin = triangle.bin;
    const uint16_t out_of_range = 7;
    std::memcpy(bin.data() + 72, &out_of_range, sizeof(out_of_range));
    rejects(Glb(triangle.json, bin), "index beyond vertices");
}

TEST(Controller3D, EveryControllerLabPackBindsItsRigToCanonicalControls) {
    App();
    for (const auto id : exosnap::kGamepadOverlayArtworkIds) {
        SCOPED_TRACE(std::string(id));
        const auto model = LoadPack(QString::fromUtf8(id.data(), static_cast<qsizetype>(id.size())));
        ASSERT_TRUE(model);
        size_t motions = 0;
        for (const auto& node : model->nodes)
            if (node.motion) {
                ++motions;
                EXPECT_NE(node.motion->control, Control::Count);
            }
        EXPECT_GE(motions, 6u);
        EXPECT_TRUE(
            std::any_of(model->nodes.begin(), model->nodes.end(), [](const auto& node) { return node.housing; }));
        EXPECT_TRUE(model->supported[static_cast<size_t>(Control::LeftStick)] ||
                    model->supported[static_cast<size_t>(Control::RightStick)]);
    }
}

TEST(Controller3D, SharedGeometryPreservesPerLayoutMechanics) {
    App();
    const auto load = [](const QString& id) {
        QStringList warnings;
        QString error;
        return SharedControllerModel(QStringLiteral(":/gamepad/controllers/") + id, warnings, error);
    };
    const auto generic = load(QStringLiteral("generic"));
    const auto fallback = load(QStringLiteral("steam_controller_2026"));
    ASSERT_TRUE(generic && fallback);
    ASSERT_EQ(generic->meshes.size(), fallback->meshes.size());
    EXPECT_TRUE(generic->supported[static_cast<size_t>(Control::Misc1)]);
    EXPECT_FALSE(fallback->supported[static_cast<size_t>(Control::Misc1)]);
    for (size_t i = 0; i < generic->meshes.size(); ++i) {
        EXPECT_EQ(static_cast<const void*>(generic->meshes[i].vertices.constData()),
                  static_cast<const void*>(fallback->meshes[i].vertices.constData()));
    }
    const auto upright = load(QStringLiteral("joycon_left"));
    const auto horizontal = load(QStringLiteral("joycon_left_horizontal"));
    ASSERT_TRUE(upright && horizontal);
    EXPECT_EQ(static_cast<const void*>(upright->meshes.front().vertices.constData()),
              static_cast<const void*>(horizontal->meshes.front().vertices.constData()));
    EXPECT_NE(upright->supported[static_cast<size_t>(Control::South)],
              horizontal->supported[static_cast<size_t>(Control::South)]);
}

TEST(Controller3D, JoyConPlayerLightsFollowOnlyConnectedPlayerAssignments) {
    App();
    for (const auto id : exosnap::kGamepadOverlayArtworkIds) {
        if (!id.starts_with("joycon_"))
            continue;
        auto model = LoadPack(QString::fromLatin1(id.data()));
        ASSERT_TRUE(model);
        ControllerState state(model, {});
        GamepadReading reading;
        constexpr std::array masks{1, 3, 7, 15, 9, 5, 13, 6, 0, 0};
        for (int i = 0; i < static_cast<int>(masks.size()); ++i) {
            reading.device.player_index = i == 8 ? -1 : i;
            reading.connected = i != 9;
            state.ApplyReading(reading, ++reading.capture_100ns);
            int lights = 0;
            for (const auto& node : model->nodes) {
                if (!node.player_light)
                    continue;
                const auto rows = RowsFor(state, node.name);
                ASSERT_EQ(rows.size(), 1u);
                EXPECT_FALSE(rows.front().movable);
                EXPECT_EQ(rows.front().active, (masks[i] & node.player_light) != 0);
                lights |= node.player_light;
            }
            EXPECT_EQ(lights, 15);
        }
    }
}

TEST(Controller3D, EveryPackRespondsToIndividualMotionsAndReturnsToRest) {
    App();
    for (const auto id : exosnap::kGamepadOverlayArtworkIds) {
        SCOPED_TRACE(std::string(id));
        const auto model = LoadPack(QString::fromUtf8(id.data(), static_cast<qsizetype>(id.size())));
        ASSERT_TRUE(model);
        ControllerState state(model, {});
        GamepadReading reading;
        reading.state.controls_normalized = true;
        for (const auto& node : model->nodes) {
            if (!node.motion)
                continue;
            SCOPED_TRACE(node.name.toStdString());
            const auto rest = RowsFor(state, node.name);
            ASSERT_FALSE(rest.empty());
            auto& control = reading.state.controls[static_cast<size_t>(node.motion->control)];
            control = Active(1);
            state.ApplyReading(reading, ++reading.capture_100ns);
            const auto moved = RowsFor(state, node.name);
            ASSERT_EQ(moved.size(), rest.size());
            for (size_t i = 0; i < moved.size(); ++i) {
                EXPECT_TRUE(moved[i].movable);
                EXPECT_TRUE(moved[i].position != rest[i].position || moved[i].rotation != rest[i].rotation);
                if (node.motion->kind != RigMotionKind::Stick)
                    EXPECT_TRUE(moved[i].active);
            }
            for (const auto& row : state.Parts().Rows())
                if (row.active)
                    EXPECT_TRUE(row.movable);
            control = {ControlStatus::Released, 0, 0};
            state.ApplyReading(reading, ++reading.capture_100ns);
            const auto reset = RowsFor(state, node.name);
            for (size_t i = 0; i < reset.size(); ++i) {
                EXPECT_FALSE(reset[i].active);
                EXPECT_EQ(reset[i].position, rest[i].position);
                EXPECT_EQ(reset[i].rotation, rest[i].rotation);
            }
        }
        if (id == "steam_controller_2026") {
            for (const auto key : {Control::Misc1, Control::LeftPaddle1, Control::LeftPaddle2, Control::RightPaddle1,
                                   Control::RightPaddle2, Control::Touchpad}) {
                EXPECT_FALSE(state.Supported(key));
                reading.state.controls[static_cast<size_t>(key)] = Active(1);
            }
            const auto generation = state.poseGeneration();
            state.ApplyReading(reading, ++reading.capture_100ns);
            EXPECT_EQ(state.poseGeneration(), generation);
        }
        if (id == "generic")
            EXPECT_TRUE(state.Supported(Control::Misc1));
    }
}

TEST(Controller3D, DeckUsesSampledPressHoldReleaseAndIndependentAnalogMotion) {
    App();
    const auto model = LoadPack(QStringLiteral("steam_deck_full"));
    ASSERT_TRUE(model);
    ControllerState state(model, {});
    EXPECT_FALSE(state.Supported(Control::Touchpad));
    EXPECT_TRUE(state.Supported(Control::Misc1));
    GamepadReading reading;
    reading.state.controls_normalized = true;
    const auto sample = [&](Control control, float value) {
        reading.state.controls[static_cast<size_t>(control)] =
            value > 0 ? Active(value) : ControlValue{ControlStatus::Released, 0, 0};
        state.ApplyReading(reading, ++reading.capture_100ns);
    };
    const auto row = [&](const char* name) {
        const auto rows = RowsFor(state, QString::fromLatin1(name));
        EXPECT_FALSE(rows.empty()) << name;
        return rows.at(0);
    };
    const auto rest = row("part__a_button");
    const auto cap = row("part__left_cap");
    const auto trigger = row("part__right_trigger");
    sample(Control::South, 1);
    const auto held = row("part__a_button");
    EXPECT_TRUE(held.active);
    EXPECT_LT(held.position.z(), rest.position.z());
    sample(Control::East, 1);
    EXPECT_TRUE(row("part__b_button").active);
    sample(Control::East, 0);
    EXPECT_FALSE(row("part__b_button").active);
    EXPECT_EQ(row("part__a_button").position, held.position);
    const std::pair<Control, const char*> paddles[] = {{Control::LeftPaddle1, "part__button_l4"},
                                                       {Control::LeftPaddle2, "part__button_l5"},
                                                       {Control::RightPaddle1, "part__button_r4"},
                                                       {Control::RightPaddle2, "part__button_r5"}};
    for (const auto& [control, name] : paddles) {
        const auto neutral = row(name);
        EXPECT_FALSE(neutral.housing);
        EXPECT_TRUE(neutral.movable);
        sample(control, 1);
        const auto pressed = row(name);
        EXPECT_GT(pressed.position.z(), neutral.position.z());
        const auto legend = row((std::string(name) + "_legend").c_str());
        EXPECT_TRUE(legend.marking);
        EXPECT_TRUE(legend.movable);
        EXPECT_TRUE(legend.active);
        EXPECT_EQ(legend.position, pressed.position);
        for (const auto& [other, part] : paddles)
            EXPECT_EQ(row(part).active, other == control) << part;
        sample(control, 1);
        EXPECT_EQ(row(name).position, pressed.position);
        sample(control, 0);
        EXPECT_EQ(row(name).position, neutral.position);
        EXPECT_FALSE(row(name).active);
        EXPECT_EQ(row("part__a_button").position, held.position);
    }
    sample(Control::RightTrigger, .5F);
    const auto half = row("part__right_trigger");
    sample(Control::RightTrigger, 1);
    const auto full = row("part__right_trigger");
    EXPECT_FALSE(qFuzzyCompare(full.rotation, trigger.rotation));
    EXPECT_TRUE(qFuzzyCompare(half.rotation, QQuaternion::slerp(trigger.rotation, full.rotation, .5F)));
    sample(Control::LeftStick, .75F);
    const auto tilted = row("part__left_cap");
    EXPECT_GT(tilted.position.x(), cap.position.x());
    sample(Control::LeftStickClick, 1);
    EXPECT_LT(row("part__left_cap").position.z(), tilted.position.z());
    sample(Control::South, 0);
    EXPECT_EQ(row("part__a_button").position, rest.position);
    EXPECT_EQ(row("part__right_trigger").rotation, full.rotation);
    EXPECT_NEAR(state.fitWidth(), 4.05F, 1e-5F);
}

TEST(Controller3D, DualSenseRigAnimatesOnlyItsOwnControlsAndClearsOnDisconnect) {
    App();
    const QString pack = kPacks + QStringLiteral("dualsense");
    const auto model = LoadPack(QStringLiteral("dualsense"));
    ASSERT_TRUE(model);
    QString error;
    const auto mapping = ControllerPressMapping(pack, error);
    ASSERT_TRUE(error.isEmpty()) << error.toStdString();
    ControllerState state(model, mapping);
    EXPECT_FALSE(state.Supported(Control::Misc2));
    EXPECT_GT(state.fitWidth(), state.fitHeight());
    const auto rest_button = RowsFor(state, QStringLiteral("part__a_button"));
    const auto rest_trigger = RowsFor(state, QStringLiteral("part__left_trigger"));
    const auto rest_cap = RowsFor(state, QStringLiteral("part__left_cap"));
    ASSERT_FALSE(rest_button.empty());
    ASSERT_FALSE(rest_trigger.empty());
    ASSERT_FALSE(rest_cap.empty());

    auto reading = ConnectedDualSense();
    reading.state.controls[static_cast<size_t>(Control::South)] = Active(1);
    reading.state.controls[static_cast<size_t>(Control::LeftTrigger)] = Active(1);
    reading.state.controls[static_cast<size_t>(Control::LeftStick)] = Active(1, 0);
    reading.state.controls[static_cast<size_t>(Control::LeftStickClick)] = Active(1);
    reading.state.controls[static_cast<size_t>(Control::Misc2)] = Active(1);
    state.ApplyReading(reading, 20);
    EXPECT_TRUE(state.connected());
    const auto button = RowsFor(state, QStringLiteral("part__a_button")).front();
    EXPECT_TRUE(button.active);
    EXPECT_EQ(button.press_color, QColor(QStringLiteral("#4cb8ff")));
    EXPECT_NEAR((button.position - rest_button.front().position).length(), 0.008F * 1.95F, 1e-4F);
    const auto trigger = RowsFor(state, QStringLiteral("part__left_trigger")).front();
    EXPECT_TRUE(trigger.active);
    EXPECT_NEAR(std::abs(QQuaternion::dotProduct(trigger.rotation, rest_trigger.front().rotation)),
                std::cos(16.0F * 3.14159265F / 360), 1e-4F);
    const auto cap = RowsFor(state, QStringLiteral("part__left_cap")).front();
    EXPECT_TRUE(cap.active);
    EXPECT_FALSE(qFuzzyCompare(cap.rotation, rest_cap.front().rotation));
    EXPECT_FALSE(RowsFor(state, QStringLiteral("part__right_cap")).front().active);
    for (const auto& row : RowsFor(state, QStringLiteral("part__top_shell")))
        EXPECT_FALSE(row.active);
    const auto generation = state.poseGeneration();
    state.ApplyReading(reading, 30);
    EXPECT_EQ(state.poseGeneration(), generation);

    reading.connected = false;
    state.ApplyReading(reading, 40);
    EXPECT_FALSE(state.connected());
    EXPECT_EQ(RowsFor(state, QStringLiteral("part__a_button")).front().position, rest_button.front().position);
    EXPECT_EQ(RowsFor(state, QStringLiteral("part__left_cap")).front().rotation, rest_cap.front().rotation);
    EXPECT_TRUE(std::none_of(state.Parts().Rows().begin(), state.Parts().Rows().end(),
                             [](const auto& row) { return row.active; }));
}

TEST(Controller3D, OnlyQualifiedDevicesReceiveANativeModel) {
    DeviceIdentity device;
    device.vendor_id = 0x054C;
    device.product_id = 0x0CE6;
    device.layout = LayoutKind::DualSense;
    EXPECT_EQ(NativeControllerPack(device), QStringLiteral(":/gamepad/controllers/dualsense"));
    device.product_id = 0x0DF2;
    EXPECT_TRUE(NativeControllerPack(device).isEmpty());
    device.vendor_id = 0x045E;
    device.product_id = 0x0B12;
    device.layout = LayoutKind::XboxSeries;
    EXPECT_TRUE(NativeControllerPack(device).isEmpty());
}
