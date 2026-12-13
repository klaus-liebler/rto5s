// SPDX-License-Identifier: EUPL-1.2
//
// Application nodes in compact form (address_space.hpp: CompactAppNode, CompactNodes) and
// references by node index (IndexedReference, IndexReferences): an address space of the base
// skeleton and a small FCU-like device, through the services a client uses on it - the same
// answers as with full Node entries.
#include "opcua_service_harness.hpp"

namespace {

using namespace harness;
using A = ua::ns0::AttributeId;

constexpr ua::NodeId ns0(ua::UInt32 id) { return ua::NodeId(0, id); }
ua::UInt32 attr(A a) { return static_cast<ua::UInt32>(a); }

ua::UInt16 g_setpoint = 5;
ua::Variant read_setpoint(void*) { return ua::Variant::Of(g_setpoint); }
ua::StatusCode write_setpoint(void*, const ua::Variant& v) {
    g_setpoint = *v.GetIf<ua::UInt16>();
    return ua::StatusCode::Good;
}
ua::Variant read_count(void* context) { return ua::Variant::Of(*static_cast<ua::UInt32*>(context)); }
ua::UInt32 g_count = 1234;

constexpr ua::NodeId kMachine(1, 1000), kSetpoint(1, 5000), kCount(1, 5001);

constexpr std::array kDeviceNodes = {
    ua::Node{.nodeId = kMachine, .nodeClass = ua::NodeClass::Object, .browseName = ua::QualifiedName(1, "Machine"),
             .displayName = ua::LocalizedText("en-US", "Maschine")},
    ua::Node{.nodeId = kSetpoint, .nodeClass = ua::NodeClass::Variable, .browseName = ua::QualifiedName(1, "Setpoint"),
             .displayName = ua::LocalizedText("en-US", "Sollwert"), .dataType = ns0(ua::ns0::DataType_UInt16),
             .accessLevel = ua::ns0::ACCESS_LEVEL_CURRENT_READ | ua::ns0::ACCESS_LEVEL_CURRENT_WRITE,
             .readCallback = &read_setpoint, .writeCallback = &write_setpoint},
    ua::Node{.nodeId = kCount, .nodeClass = ua::NodeClass::Variable, .browseName = ua::QualifiedName(1, "Count"),
             .displayName = ua::LocalizedText("en-US", "Count"), .dataType = ns0(ua::ns0::DataType_UInt32),
             .accessLevel = ua::ns0::ACCESS_LEVEL_CURRENT_READ, .readCallback = &read_count, .userContext = &g_count},
};
constexpr std::array kDeviceReferences = {
    ua::ReferenceEntry{ns0(ua::ns0::ObjectsFolder), ns0(ua::ns0::Organizes), true, kMachine},
    ua::ReferenceEntry{kMachine, ns0(ua::ns0::Organizes), false, ns0(ua::ns0::ObjectsFolder)},
    ua::ReferenceEntry{kMachine, ns0(ua::ns0::HasTypeDefinition), true, ns0(ua::ns0::FolderType)},
    ua::ReferenceEntry{kMachine, ns0(ua::ns0::HasComponent), true, kSetpoint},
    ua::ReferenceEntry{kSetpoint, ns0(ua::ns0::HasComponent), false, kMachine},
    ua::ReferenceEntry{kSetpoint, ns0(ua::ns0::HasTypeDefinition), true, ns0(ua::ns0::BaseDataVariableType)},
    ua::ReferenceEntry{kMachine, ns0(ua::ns0::HasComponent), true, kCount},
    ua::ReferenceEntry{kCount, ns0(ua::ns0::HasComponent), false, kMachine},
    ua::ReferenceEntry{kCount, ns0(ua::ns0::HasTypeDefinition), true, ns0(ua::ns0::BaseDataVariableType)},
};
constexpr auto kReferences = ua::JoinReferences(ua::kBaseReferences, kDeviceReferences);

// compact: the base skeleton as Node entries, the device as CompactAppNode entries
constexpr auto kCompactNodes = ua::CompactNodes(kDeviceNodes);
constexpr auto kCompactReferences = ua::IndexReferences(ua::kBaseNodes, kReferences, nullptr, kCompactNodes);
constexpr ua::AddressSpace kCompactSpace(ua::kBaseNodes, kCompactReferences, nullptr, kCompactNodes);

// the same address space with full Node entries
constexpr auto kFullNodes = ua::JoinNodes(ua::kBaseNodes, kDeviceNodes);
static_assert(ua::AllReferencesResolve(kFullNodes, kReferences));
constexpr auto kFullReferences = ua::IndexReferences(kFullNodes, kReferences);
constexpr ua::AddressSpace kFullSpace(kFullNodes, kFullReferences);

// The compact forms are what flash holds: 8 bytes a reference, 40 a node on the Cortex-M.
static_assert(sizeof(ua::IndexedReference) == 8);
static_assert(kCompactNodes.locale == "en-US");

class CompactNodesTest : public ServiceTest {
public:
    CompactNodesTest() : ServiceTest(kCompactSpace) {}
};

TEST_F(CompactNodesTest, ReadsTheAttributesOfACompactNode) {
    const DataValue cls = read({.node = kSetpoint, .attribute = attr(A::NodeClass)});
    ASSERT_EQ(cls.status, ua::StatusCode::Good);
    EXPECT_EQ(*cls.value.GetIf<ua::Int32>(), static_cast<ua::Int32>(ua::NodeClass::Variable));
    EXPECT_EQ(*read({.node = kSetpoint, .attribute = attr(A::BrowseName)}).value.GetIf<ua::QualifiedName>(),
              ua::QualifiedName(1, "Setpoint"));
    EXPECT_EQ(*read({.node = kSetpoint, .attribute = attr(A::DisplayName)}).value.GetIf<ua::LocalizedText>(),
              ua::LocalizedText("en-US", "Sollwert"));
    EXPECT_EQ(*read({.node = kSetpoint, .attribute = attr(A::DataType)}).value.GetIf<ua::NodeId>(),
              ns0(ua::ns0::DataType_UInt16));
    EXPECT_EQ(*read({.node = kSetpoint, .attribute = attr(A::ValueRank)}).value.GetIf<ua::Int32>(), -1);
    EXPECT_EQ(*read({.node = kCount}).value.GetIf<ua::UInt32>(), 1234u);
    // an Object has no DataType
    EXPECT_EQ(read({.node = kMachine, .attribute = attr(A::DataType)}).status, ua::StatusCode::BadAttributeIdInvalid);
}

TEST_F(CompactNodesTest, WritesThroughTheCallback) {
    EXPECT_EQ(write({.node = kSetpoint, .value = ua::Variant::Of(ua::UInt16{77})}), ua::StatusCode::Good);
    EXPECT_EQ(g_setpoint, 77);
    EXPECT_EQ(*read({.node = kSetpoint}).value.GetIf<ua::UInt16>(), 77);
    EXPECT_EQ(write({.node = kSetpoint, .value = ua::Variant::Of(ua::Int32{1})}), ua::StatusCode::BadTypeMismatch);
    EXPECT_EQ(write({.node = kCount, .value = ua::Variant::Of(ua::UInt32{1})}), ua::StatusCode::BadNotWritable);
}

TEST_F(CompactNodesTest, BrowsesBothDirections) {
    const BrowseResult machine = browse({.node = kMachine, .direction = 2});
    ASSERT_EQ(machine.status, ua::StatusCode::Good);
    ASSERT_EQ(machine.references.size(), 4u);
    EXPECT_EQ(machine.references[0].target, ns0(ua::ns0::FolderType));
    EXPECT_EQ(machine.references[1].target, kSetpoint);
    EXPECT_EQ(machine.references[1].browseName, ua::QualifiedName(1, "Setpoint"));
    EXPECT_EQ(machine.references[1].nodeClass, static_cast<ua::Int32>(ua::NodeClass::Variable));
    EXPECT_EQ(machine.references[1].typeDefinition, ns0(ua::ns0::BaseDataVariableType));
    EXPECT_EQ(machine.references[2].target, kCount);
    EXPECT_FALSE(machine.references[3].forward);
    EXPECT_EQ(machine.references[3].target, ns0(ua::ns0::ObjectsFolder));
    // from namespace 0 (a Node entry) to the compact nodes
    const BrowseResult objects = browse({.node = ns0(ua::ns0::ObjectsFolder)});
    bool found = false;
    for (const Reference& ref : objects.references) found = found || ref.target == kMachine;
    EXPECT_TRUE(found);
}

// Every node and every reference of the compact space is the one of the full space.
TEST(CompactNodes, SameNodesAndReferencesAsFullEntries) {
    for (const ua::Node& n : kFullNodes) {
        const ua::NodeRef compact = kCompactSpace.FindNode(n.nodeId);
        ASSERT_TRUE(compact);
        const ua::Node c = compact.Get();
        EXPECT_EQ(c.nodeClass, n.nodeClass);
        EXPECT_EQ(c.browseName, n.browseName);
        EXPECT_EQ(c.displayName, n.displayName);
        EXPECT_EQ(c.dataType, n.dataType);
        EXPECT_EQ(c.accessLevel, n.accessLevel);
        EXPECT_EQ(c.readCallback, n.readCallback);
        EXPECT_EQ(c.writeCallback, n.writeCallback);
        EXPECT_EQ(c.userContext, n.userContext);
        for (bool forward : {true, false}) {
            std::vector<ua::ReferenceEntry> a, b;
            kFullSpace.ForEachReference(n.nodeId, forward, [&](const ua::ReferenceEntry& r) { a.push_back(r); });
            kCompactSpace.ForEachReference(n.nodeId, forward, [&](const ua::ReferenceEntry& r) { b.push_back(r); });
            ASSERT_EQ(a.size(), b.size());
            for (std::size_t i = 0; i < a.size(); ++i) {
                EXPECT_EQ(a[i].sourceId, b[i].sourceId);
                EXPECT_EQ(a[i].referenceTypeId, b[i].referenceTypeId);
                EXPECT_EQ(a[i].isForward, b[i].isForward);
                EXPECT_EQ(a[i].targetId, b[i].targetId);
            }
        }
    }
    EXPECT_FALSE(kCompactSpace.FindNode(ua::NodeId(1, 4711)));
    EXPECT_FALSE(kCompactSpace.FindNode(ua::NodeId(2, 1000)));  // the namespace counts
}

}  // namespace
