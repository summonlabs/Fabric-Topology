// Fabric Topology - contract regression tests.
// Copyright 2026 Summon Software Labs.
// Distributed under the Apache License, Version 2.0.
//
// Each case pins one promise of the public contract: scope authority, replay, reconciliation,
// attachment and support relationships, durability, recovery and the coordinator runtime.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "fabric_topology/fabric_topology.hpp"
#include "fabric_topology/runtime/coordinator.hpp"
#include "fabric_topology/runtime/frame_transport.hpp"
#include "fabric_topology/runtime/publisher_client.hpp"
#include "test_framework.hpp"
#include "topology_fixture.hpp"

using namespace fabric_topology;

namespace {

const TopologyDomainId kOther = TopologyDomainId::from_trusted("dom-other");

struct TempDirectory {
    std::filesystem::path path;

    explicit TempDirectory(const std::string& name) {
        path = std::filesystem::temp_directory_path() / ("fabric_topology_contract_" + name);
        std::error_code error;
        std::filesystem::remove_all(path, error);
        std::filesystem::create_directories(path, error);
    }
    ~TempDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    [[nodiscard]] std::string file(const std::string& name) const { return (path / name).string(); }
};

std::string read_all(const std::string& path) {
    const std::ifstream stream(path, std::ios::binary);
    std::ostringstream bytes;
    bytes << stream.rdbuf();
    return bytes.str();
}

void write_all(const std::string& path, const std::string& bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

/// Another publisher with its own grant, and the context it works with.
AuthorityContext join(TopologyEngine& engine, const std::string& name, const TopologyDomainId& domain,
                      GrantMode mode = GrantMode::AuthoritativeWrite, const std::string& boot = {}) {
    PublisherRegistration registration;
    registration.publisher = PublisherId::from_trusted("pub-" + name);
    registration.worker_boot = WorkerBootId::from_trusted("boot-" + (boot.empty() ? name : boot));
    registration.coordinator_epoch = engine.coordinator_epoch();
    registration.grants.push_back(ScopeGrant{domain, mode});
    if (!outcome_is_success(engine.register_publisher(registration).outcome())) {
        FT_FAIL("the publisher was not registered");
    }
    AuthorityContext context;
    context.coordinator_epoch = engine.coordinator_epoch();
    context.publisher = registration.publisher;
    context.worker_boot = registration.worker_boot;
    context.evidence_generation = EvidenceGeneration{1};
    return context;
}

void define(TopologyEngine& engine, const TopologyDomainId& domain) {
    DomainDefinition definition;
    definition.id = domain;
    definition.kind = ScopeKind::AdministrativeDomain;
    static_cast<void>(engine.define_domain(definition));
}

TopologyNodeId node_in(ft_test::Fixture& fixture, const AuthorityContext& context,
                       const TopologyDomainId& domain, const std::string& entity, NodeClass node_class) {
    static_cast<void>(fixture.add_entity(entity, node_class_entity_class(node_class)));
    AddNodeRequest request;
    request.entity_id = entity;
    request.node_class = node_class;
    request.domain = domain;
    const MutationResult result = fixture.engine->add_node(context, request);
    if (!result.accepted()) {
        FT_FAIL(result.status.one_line());
    }
    return *result.node;
}

ObservedNode seen(const TopologyNodeId& id, const std::string& entity, NodeClass node_class,
                  TopologyTier tier = TopologyTier::Leaf) {
    ObservedNode node;
    node.node_id = id;
    node.entity_id = entity;
    node.node_class = node_class;
    node.tier = tier;
    return node;
}

ObservedEdge link(RelationClass relation, const TopologyNodeId& from, const TopologyNodeId& to,
                  std::uint64_t evidence = 1) {
    ObservedEdge edge;
    edge.relation = relation;
    edge.from = from;
    edge.to = to;
    edge.layer = ft_test::Fixture::effective_layer(relation, std::nullopt);
    edge.evidence_generation = EvidenceGeneration{evidence};
    return edge;
}

Publication publication(const std::string& id, PublicationMode mode,
                        const TopologyDomainId& domain = TopologyDomainId::from_trusted("dom-test")) {
    Publication value;
    value.id = PublicationId::from_trusted(id);
    value.domain = domain;
    value.mode = mode;
    value.type = PublicationType::Synthetic;
    value.source = DiscoverySource::SyntheticGenerator;
    return value;
}

/// Two switches and a link between ports, the smallest graph with something to lose.
struct Pair {
    TopologyNodeId a;
    TopologyNodeId b;
    TopologyEdgeId edge;
};

Pair two_ports(ft_test::Fixture& fixture) {
    Pair pair;
    pair.a = fixture.add_node("ent-a", NodeClass::PhysicalPort, TopologyTier::Leaf);
    pair.b = fixture.add_node("ent-b", NodeClass::PhysicalPort, TopologyTier::Leaf);
    pair.edge = fixture.add_edge(RelationClass::ConnectedTo, pair.a, pair.b);
    if (pair.edge.empty()) {
        FT_FAIL("the link was not added");
    }
    return pair;
}

struct Attached {
    TopologyNodeId sw_a;
    TopologyNodeId sw_b;
    TopologyNodeId port;
    TopologyEdgeId edge;
};

Attached attached_port(ft_test::Fixture& fixture) {
    Attached value;
    value.sw_a = fixture.add_node("ent-sw-a", NodeClass::Switch, TopologyTier::Leaf);
    value.sw_b = fixture.add_node("ent-sw-b", NodeClass::Switch, TopologyTier::Leaf);
    value.port = fixture.add_node("ent-port", NodeClass::PhysicalPort, TopologyTier::Leaf);
    AttachEndpointRequest attach;
    attach.endpoint = value.port;
    attach.target = value.sw_a;
    attach.domain = fixture.domain;
    attach.attachment = AttachmentId::from_trusted("att-1");
    const MutationResult result = fixture.engine->attach_endpoint(fixture.context(), attach);
    if (!result.accepted()) {
        FT_FAIL(result.status.one_line());
    }
    value.edge = *result.edge;
    return value;
}

/// A value of its own: a member of a temporary does not outlive the statement it is read in.
template <class Value>
Value copy_of(Value value) {
    return value;
}

LifecycleState lifecycle_of(const TopologyEngine& engine, const TopologyEdgeId& id) {
    const std::optional<TopologyEdge> edge = engine.edge(id);
    return edge.has_value() ? edge->lifecycle : LifecycleState::Unknown;
}

TopologyEngineOptions durable(const std::shared_ptr<InMemoryEntityDirectory>& directory,
                              const std::string& path,
                              PersistenceMode mode = PersistenceMode::Immediate) {
    TopologyEngineOptions options;
    options.directory = directory;
    options.persistence_path = path;
    options.persistence_mode = mode;
    return options;
}

/// A fixture whose engine keeps a durable image.
ft_test::Fixture durable_fixture(const std::string& path, PersistenceMode mode = PersistenceMode::Immediate) {
    ft_test::Fixture fixture;
    fixture.directory = std::make_shared<InMemoryEntityDirectory>();
    fixture.engine = std::make_unique<TopologyEngine>(durable(fixture.directory, path, mode));
    define(*fixture.engine, fixture.domain);
    static_cast<void>(join(*fixture.engine, "test", fixture.domain, GrantMode::AuthoritativeWrite, "test-1"));
    return fixture;
}

}  // namespace

// ---------------------------------------------------------------------------
// Scope, identity and evidence
// ---------------------------------------------------------------------------

FT_TEST(contract, publication_cannot_take_a_node_of_another_scope) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    define(*fixture.engine, kOther);
    const AuthorityContext other = join(*fixture.engine, "other", kOther);
    const TopologyNodeId id = node_in(fixture, other, kOther, "ent-x", NodeClass::Switch);

    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.nodes.push_back(seen(id, "ent-x", NodeClass::Switch, TopologyTier::Spine));
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::DomainViolation);
    FT_CHECK_EQ(copy_of(fixture.engine->node(id)->tier), TopologyTier::Unspecified);
}

FT_TEST(contract, add_node_cannot_take_a_node_of_another_scope) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    define(*fixture.engine, kOther);
    const AuthorityContext other = join(*fixture.engine, "other", kOther);
    const TopologyNodeId id = node_in(fixture, other, kOther, "ent-x", NodeClass::Switch);

    AddNodeRequest request;
    request.node_id = id;
    request.entity_id = "ent-x";
    request.node_class = NodeClass::Switch;
    request.tier = TopologyTier::Spine;
    request.domain = fixture.domain;
    FT_CHECK_EQ(fixture.engine->add_node(fixture.context(), request).status.outcome(), Outcome::DomainViolation);
    FT_CHECK_EQ(copy_of(fixture.engine->node(id)->tier), TopologyTier::Unspecified);
}

FT_TEST(contract, add_node_refuses_another_node_class) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    FT_CHECK(!fixture.add_node("ent-ep", NodeClass::FabricEndpoint).empty());
    AddNodeRequest request;
    request.entity_id = "ent-ep";
    request.node_class = NodeClass::LogicalEndpoint;
    request.domain = fixture.domain;
    FT_CHECK_EQ(fixture.engine->add_node(fixture.context(), request).status.outcome(),
                Outcome::IncompatibleEntityClass);
}

FT_TEST(contract, publication_refuses_another_node_class) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const TopologyNodeId id = fixture.add_node("ent-ep", NodeClass::FabricEndpoint);
    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.nodes.push_back(seen(id, "ent-ep", NodeClass::LogicalEndpoint, TopologyTier::Unspecified));
    const TopologyGeneration before = fixture.engine->generation();
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(),
                Outcome::IncompatibleEntityClass);
    FT_CHECK_EQ(fixture.engine->generation(), before);
}

FT_TEST(contract, an_observation_of_an_older_entity_generation_is_refused) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    static_cast<void>(fixture.add_entity("ent-x", EntityClass::Switch, EntityGeneration{3}));
    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.nodes.push_back(seen(TopologyNodeId::from_trusted("n-x"), "ent-x", NodeClass::Switch));
    value.nodes.front().entity_generation = EntityGeneration{2};
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(),
                Outcome::StaleEntityGeneration);
}

FT_TEST(contract, a_relationship_needs_endpoints_the_registry_still_holds) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const TopologyNodeId a = fixture.add_node("ent-a", NodeClass::PhysicalPort);
    const TopologyNodeId b = fixture.add_node("ent-b", NodeClass::PhysicalPort);
    static_cast<void>(fixture.directory->bump_generation("ent-a", EntityGeneration{2}));
    AddRelationshipRequest request;
    request.relation = RelationClass::ConnectedTo;
    request.from = a;
    request.to = b;
    request.domain = fixture.domain;
    FT_CHECK_EQ(fixture.engine->add_relationship(fixture.context(), request).status.outcome(),
                Outcome::StaleEntityGeneration);
    FT_CHECK_EQ(fixture.engine->edge_count(), std::size_t{0});
}

FT_TEST(contract, a_registry_change_elsewhere_does_not_block_a_publication) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    define(*fixture.engine, kOther);
    const AuthorityContext other = join(*fixture.engine, "other", kOther);
    static_cast<void>(node_in(fixture, other, kOther, "ent-x", NodeClass::Switch));
    static_cast<void>(fixture.directory->retire("ent-x"));

    static_cast<void>(fixture.add_entity("ent-mine", EntityClass::Switch));
    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.nodes.push_back(seen(TopologyNodeId::from_trusted("n-mine"), "ent-mine", NodeClass::Switch));
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::Committed);
}

FT_TEST(contract, identifiers_that_cannot_be_stored_are_refused) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const TopologyNodeId a = fixture.add_node("ent-a", NodeClass::PhysicalPort);
    const TopologyNodeId b = fixture.add_node("ent-b", NodeClass::PhysicalPort);
    AddRelationshipRequest request;
    request.relationship_id = RelationshipId::from_trusted("has a space");
    request.relation = RelationClass::ConnectedTo;
    request.from = a;
    request.to = b;
    request.domain = fixture.domain;
    FT_CHECK_EQ(fixture.engine->add_relationship(fixture.context(), request).status.outcome(),
                Outcome::MalformedRequest);

    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.edges.push_back(link(RelationClass::ConnectedTo, a, b));
    value.edges.front().relationship_id = RelationshipId::from_trusted("has a space");
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::MalformedRequest);
}

FT_TEST(contract, a_reused_relationship_identity_is_refused) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Pair pair = two_ports(fixture);
    const TopologyNodeId c = fixture.add_node("ent-c", NodeClass::PhysicalPort);
    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.edges.push_back(link(RelationClass::ConnectedTo, pair.a, c));
    value.edges.front().relationship_id = fixture.engine->edge(pair.edge)->relationship_id;
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::DuplicateIdentity);
    FT_CHECK_EQ(copy_of(fixture.engine->relationship(value.edges.front().relationship_id)->id), pair.edge);
}

// ---------------------------------------------------------------------------
// Publications
// ---------------------------------------------------------------------------

FT_TEST(contract, snapshot_removes_a_node_reported_absent) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const TopologyNodeId id = fixture.add_node("ent-x", NodeClass::Switch, TopologyTier::Leaf);
    Publication value = publication("pub-1", PublicationMode::AuthoritativeSnapshot);
    value.nodes.push_back(seen(id, "ent-x", NodeClass::Switch));
    value.nodes.front().present = false;
    const PublicationResult result = fixture.engine->publish(fixture.context(), value);
    FT_CHECK_EQ(result.status.outcome(), Outcome::Committed);
    FT_CHECK_EQ(result.nodes_removed, std::size_t{1});
    FT_CHECK(!fixture.engine->node(id).has_value());
}

FT_TEST(contract, incremental_publication_cannot_remove_a_node) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const TopologyNodeId id = fixture.add_node("ent-x", NodeClass::Switch, TopologyTier::Leaf);
    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.nodes.push_back(seen(id, "ent-x", NodeClass::Switch));
    value.nodes.front().present = false;
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::MalformedRequest);
}

FT_TEST(contract, publication_identifiers_belong_to_their_publisher) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    define(*fixture.engine, kOther);
    const AuthorityContext other = join(*fixture.engine, "other", kOther);
    static_cast<void>(fixture.add_entity("ent-a", EntityClass::Switch));
    static_cast<void>(fixture.add_entity("ent-b", EntityClass::Switch));
    Publication mine = publication("pub-1", PublicationMode::Incremental);
    mine.nodes.push_back(seen(TopologyNodeId::from_trusted("n-a"), "ent-a", NodeClass::Switch));
    Publication theirs = publication("pub-1", PublicationMode::Incremental, kOther);
    theirs.nodes.push_back(seen(TopologyNodeId::from_trusted("n-b"), "ent-b", NodeClass::Switch));
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), mine).status.outcome(), Outcome::Committed);
    FT_CHECK_EQ(fixture.engine->publish(other, theirs).status.outcome(), Outcome::Committed);
    FT_CHECK(fixture.engine->node_for_entity("ent-b").has_value());
}

FT_TEST(contract, a_publication_identifier_names_one_content) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    static_cast<void>(fixture.add_entity("ent-a", EntityClass::Switch));
    static_cast<void>(fixture.add_entity("ent-b", EntityClass::Switch));
    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.nodes.push_back(seen(TopologyNodeId::from_trusted("n-a"), "ent-a", NodeClass::Switch));
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::Committed);
    value.nodes.front() = seen(TopologyNodeId::from_trusted("n-b"), "ent-b", NodeClass::Switch);
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::Conflict);
}

FT_TEST(contract, a_replay_is_known_before_its_generation_is_checked) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    static_cast<void>(fixture.add_node("ent-first", NodeClass::Switch));
    static_cast<void>(fixture.add_entity("ent-a", EntityClass::Switch));
    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.expected_generation = fixture.engine->generation();
    value.nodes.push_back(seen(TopologyNodeId::from_trusted("n-a"), "ent-a", NodeClass::Switch));
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::Committed);
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::Idempotent);
}

FT_TEST(contract, partial_observation_cannot_declare_a_relationship_absent) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Pair pair = two_ports(fixture);
    Publication value = publication("pub-1", PublicationMode::PartialObservation);
    value.declared_absent_relationships.push_back(fixture.engine->edge(pair.edge)->relationship_id);
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::MalformedRequest);
    FT_CHECK_EQ(lifecycle_of(*fixture.engine, pair.edge), LifecycleState::Current);
}

FT_TEST(contract, declared_absences_need_an_authoritative_grant) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Pair pair = two_ports(fixture);
    const AuthorityContext helper = join(*fixture.engine, "helper", fixture.domain, GrantMode::IncrementalWrite);
    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.declared_absent_relationships.push_back(fixture.engine->edge(pair.edge)->relationship_id);
    FT_CHECK(!fixture.engine->publish(helper, value).committed());
    FT_CHECK_EQ(lifecycle_of(*fixture.engine, pair.edge), LifecycleState::Current);
}

FT_TEST(contract, an_unchanged_publication_counts_once_and_names_stale_entries) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Pair pair = two_ports(fixture);
    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.nodes.push_back(seen(pair.a, "ent-a", NodeClass::PhysicalPort));
    value.edges.push_back(link(RelationClass::ConnectedTo, pair.a, pair.b, 5));
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::Committed);
    value.id = PublicationId::from_trusted("pub-2");
    value.edges.front().evidence_generation = EvidenceGeneration{2};
    const PublicationResult result = fixture.engine->publish(fixture.context(), value);
    FT_CHECK_EQ(result.status.outcome(), Outcome::Idempotent);
    FT_CHECK_EQ(result.nodes_unchanged, std::size_t{1});
    FT_CHECK_EQ(result.edges_unchanged, std::size_t{1});
    FT_CHECK(result.status.find("stale_entries") != nullptr);
}

FT_TEST(contract, a_snapshot_can_move_an_attachment) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Attached before = attached_port(fixture);
    Publication value = publication("pub-1", PublicationMode::AuthoritativeSnapshot);
    value.nodes.push_back(seen(before.sw_a, "ent-sw-a", NodeClass::Switch));
    value.nodes.push_back(seen(before.sw_b, "ent-sw-b", NodeClass::Switch));
    value.nodes.push_back(seen(before.port, "ent-port", NodeClass::PhysicalPort));
    value.edges.push_back(link(RelationClass::AttachedTo, before.port, before.sw_b));
    value.edges.front().attachment = AttachmentId::from_trusted("att-1");
    value.edges.front().exclusive_attachment = true;
    const PublicationResult result = fixture.engine->publish(fixture.context(), value);
    if (!result.committed()) {
        FT_FAIL(result.status.one_line());
    }
    FT_CHECK(!fixture.engine->edge(before.edge).has_value());
    FT_CHECK(fixture.engine->validate().valid);
}

FT_TEST(contract, a_snapshot_can_turn_a_containment_around) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const TopologyNodeId site = fixture.add_node("ent-site", NodeClass::Site, TopologyTier::Leaf);
    const TopologyNodeId rack = fixture.add_node("ent-rack", NodeClass::RackNetworkDomain, TopologyTier::Leaf);
    FT_CHECK(!fixture.add_edge(RelationClass::Contains, site, rack).empty());
    Publication value = publication("pub-1", PublicationMode::AuthoritativeSnapshot);
    value.nodes.push_back(seen(site, "ent-site", NodeClass::Site));
    value.nodes.push_back(seen(rack, "ent-rack", NodeClass::RackNetworkDomain));
    value.edges.push_back(link(RelationClass::Contains, rack, site));
    const PublicationResult result = fixture.engine->publish(fixture.context(), value);
    if (!result.committed()) {
        FT_FAIL(result.status.one_line());
    }
    FT_CHECK_EQ(fixture.engine->edge_count(), std::size_t{1});
}

FT_TEST(contract, a_relationship_cannot_be_present_and_absent) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Pair pair = two_ports(fixture);
    Publication value = publication("pub-1", PublicationMode::Incremental);
    value.edges.push_back(link(RelationClass::ConnectedTo, pair.a, pair.b, 4));
    value.declared_absent_relationships.push_back(fixture.engine->edge(pair.edge)->relationship_id);
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::Conflict);
    FT_CHECK_EQ(lifecycle_of(*fixture.engine, pair.edge), LifecycleState::Current);
}

FT_TEST(contract, a_snapshot_carries_support_in_any_order) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    static_cast<void>(fixture.add_entity("ent-a", EntityClass::Port));
    static_cast<void>(fixture.add_entity("ent-b", EntityClass::Port));
    const TopologyNodeId a = TopologyNodeId::from_trusted("n-a");
    const TopologyNodeId b = TopologyNodeId::from_trusted("n-b");
    Publication value = publication("pub-1", PublicationMode::AuthoritativeSnapshot);
    value.nodes.push_back(seen(a, "ent-a", NodeClass::PhysicalPort));
    value.nodes.push_back(seen(b, "ent-b", NodeClass::PhysicalPort));
    // Whatever order the relation names give, one of the two pairs has its support second.
    value.edges.push_back(link(RelationClass::TunneledOver, a, b));
    value.edges.push_back(link(RelationClass::UplinkTo, a, b));
    value.edges.push_back(link(RelationClass::LogicallyConnectedTo, a, b));
    value.edges.push_back(link(RelationClass::ConnectedTo, a, b));
    value.edges[1].edge_id = TopologyEdgeId::from_trusted("e-uplink");
    value.edges[3].edge_id = TopologyEdgeId::from_trusted("e-cable");
    value.edges[0].supported_by = value.edges[1].edge_id;
    value.edges[2].supported_by = value.edges[3].edge_id;
    const PublicationResult result = fixture.engine->publish(fixture.context(), value);
    if (!result.committed()) {
        FT_FAIL(result.status.one_line());
    }
    FT_CHECK_EQ(fixture.engine->edge_count(), std::size_t{4});
}

FT_TEST(contract, a_snapshot_that_drops_a_support_releases_what_rested_on_it) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    define(*fixture.engine, kOther);
    CrossDomainRule rule;
    rule.from_domain = fixture.domain;
    rule.to_domain = kOther;
    rule.relation = RelationClass::LogicallyConnectedTo;
    rule.symmetric = true;
    static_cast<void>(fixture.engine->define_cross_domain_rule(rule));
    const AuthorityContext other = join(*fixture.engine, "other", kOther);
    const Pair pair = two_ports(fixture);
    const TopologyNodeId c = node_in(fixture, other, kOther, "ent-c", NodeClass::PhysicalPort);
    const TopologyNodeId d = node_in(fixture, other, kOther, "ent-d", NodeClass::PhysicalPort);
    AddRelationshipRequest logical;
    logical.relation = RelationClass::LogicallyConnectedTo;
    logical.from = c;
    logical.to = d;
    logical.domain = kOther;
    logical.supported_by = pair.edge;
    const MutationResult rests = fixture.engine->add_relationship(other, logical);
    FT_CHECK(rests.accepted());

    Publication value = publication("pub-1", PublicationMode::AuthoritativeSnapshot);
    value.nodes.push_back(seen(pair.a, "ent-a", NodeClass::PhysicalPort));
    value.nodes.push_back(seen(pair.b, "ent-b", NodeClass::PhysicalPort));
    const PublicationResult result = fixture.engine->publish(fixture.context(), value);
    if (!result.committed()) {
        FT_FAIL(result.status.one_line());
    }
    const std::optional<TopologyEdge> edge = fixture.engine->edge(*rests.edge);
    FT_CHECK(edge.has_value());
    FT_CHECK(!edge->supported_by.has_value());
    FT_CHECK_EQ(edge->lifecycle, LifecycleState::RevalidationRequired);
    FT_CHECK(fixture.engine->validate().valid);
}

FT_TEST(contract, a_snapshot_can_drop_a_node_that_another_scope_uses) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    define(*fixture.engine, kOther);
    CrossDomainRule rule;
    rule.from_domain = fixture.domain;
    rule.to_domain = kOther;
    rule.relation = RelationClass::ConnectedTo;
    rule.symmetric = true;
    static_cast<void>(fixture.engine->define_cross_domain_rule(rule));
    const AuthorityContext other = join(*fixture.engine, "other", kOther);
    const TopologyNodeId mine = fixture.add_node("ent-a", NodeClass::PhysicalPort);
    const TopologyNodeId theirs = node_in(fixture, other, kOther, "ent-b", NodeClass::PhysicalPort);
    PublisherRegistration both;
    both.publisher = PublisherId::from_trusted("pub-both");
    both.worker_boot = WorkerBootId::from_trusted("boot-both");
    both.coordinator_epoch = fixture.engine->coordinator_epoch();
    both.grants = {ScopeGrant{fixture.domain, GrantMode::IncrementalWrite},
                   ScopeGrant{kOther, GrantMode::IncrementalWrite}};
    static_cast<void>(fixture.engine->register_publisher(both));
    AuthorityContext context = fixture.context();
    context.publisher = both.publisher;
    context.worker_boot = both.worker_boot;
    AddRelationshipRequest cable;
    cable.relation = RelationClass::ConnectedTo;
    cable.from = mine;
    cable.to = theirs;
    cable.domain = kOther;
    cable.allow_cross_domain = true;
    const MutationResult added = fixture.engine->add_relationship(context, cable);
    FT_CHECK(added.accepted());

    Publication value = publication("pub-1", PublicationMode::AuthoritativeSnapshot);
    const PublicationResult first = fixture.engine->publish(fixture.context(), value);
    if (!first.committed()) {
        FT_FAIL(first.status.one_line());
    }
    FT_CHECK_EQ(copy_of(fixture.engine->node(mine)->lifecycle), LifecycleState::Retired);
    FT_CHECK_EQ(lifecycle_of(*fixture.engine, *added.edge), LifecycleState::RevalidationRequired);

    // The node is retired once. The same snapshot changes nothing any more.
    value.id = PublicationId::from_trusted("pub-2");
    FT_CHECK_EQ(fixture.engine->publish(fixture.context(), value).status.outcome(), Outcome::Idempotent);
}

// ---------------------------------------------------------------------------
// Mutations
// ---------------------------------------------------------------------------

FT_TEST(contract, an_attachment_slot_is_taken_with_or_without_the_exclusive_flag) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Attached before = attached_port(fixture);
    AttachEndpointRequest attach;
    attach.endpoint = before.port;
    attach.target = before.sw_b;
    attach.domain = fixture.domain;
    attach.attachment = AttachmentId::from_trusted("att-1");
    attach.exclusive = false;
    FT_CHECK_EQ(fixture.engine->attach_endpoint(fixture.context(), attach).status.outcome(),
                Outcome::RelationshipConflict);
    FT_CHECK(fixture.engine->validate().valid);
}

FT_TEST(contract, an_attachment_moves) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Attached before = attached_port(fixture);
    MoveAttachmentRequest move;
    move.attachment_edge = before.edge;
    move.new_target = before.sw_b;
    move.domain = fixture.domain;
    move.attachment = AttachmentId::from_trusted("att-1");
    const MutationResult result = fixture.engine->move_attachment(fixture.context(), move);
    if (!result.accepted()) {
        FT_FAIL(result.status.one_line());
    }
    FT_CHECK_EQ(copy_of(fixture.engine->edge(*result.edge)->to), before.sw_b);
    FT_CHECK_EQ(lifecycle_of(*fixture.engine, *result.edge), LifecycleState::Current);
    FT_CHECK(lifecycle_of(*fixture.engine, before.edge) != LifecycleState::Current);
    FT_CHECK(fixture.engine->validate().valid);
}

FT_TEST(contract, a_cascade_needs_authority_over_every_scope_it_reaches) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    define(*fixture.engine, kOther);
    CrossDomainRule rule;
    rule.from_domain = fixture.domain;
    rule.to_domain = kOther;
    rule.relation = RelationClass::ConnectedTo;
    rule.symmetric = true;
    static_cast<void>(fixture.engine->define_cross_domain_rule(rule));
    const TopologyNodeId mine = fixture.add_node("ent-a", NodeClass::PhysicalPort);
    PublisherRegistration both;
    both.publisher = PublisherId::from_trusted("pub-both");
    both.worker_boot = WorkerBootId::from_trusted("boot-both");
    both.coordinator_epoch = fixture.engine->coordinator_epoch();
    both.grants = {ScopeGrant{fixture.domain, GrantMode::AuthoritativeWrite},
                   ScopeGrant{kOther, GrantMode::AuthoritativeWrite}};
    static_cast<void>(fixture.engine->register_publisher(both));
    AuthorityContext context = fixture.context();
    context.publisher = both.publisher;
    context.worker_boot = both.worker_boot;
    const TopologyNodeId theirs = node_in(fixture, context, kOther, "ent-b", NodeClass::PhysicalPort);
    AddRelationshipRequest cable;
    cable.relation = RelationClass::ConnectedTo;
    cable.from = mine;
    cable.to = theirs;
    cable.domain = kOther;
    cable.allow_cross_domain = true;
    const MutationResult added = fixture.engine->add_relationship(context, cable);
    FT_CHECK(added.accepted());

    RemoveNodeRequest remove;
    remove.node = mine;
    remove.cascade_relationships = true;
    FT_CHECK_EQ(fixture.engine->remove_node(fixture.context(), remove).status.outcome(),
                Outcome::UnauthorizedScope);
    FT_CHECK(fixture.engine->edge(*added.edge).has_value());
    FT_CHECK(fixture.engine->remove_node(context, remove).accepted());
}

FT_TEST(contract, removing_a_support_releases_what_rested_on_it) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Pair pair = two_ports(fixture);
    const TopologyNodeId c = fixture.add_node("ent-c", NodeClass::PhysicalPort);
    const TopologyNodeId d = fixture.add_node("ent-d", NodeClass::PhysicalPort);
    AddRelationshipRequest logical;
    logical.relation = RelationClass::LogicallyConnectedTo;
    logical.from = c;
    logical.to = d;
    logical.domain = fixture.domain;
    logical.supported_by = pair.edge;
    const MutationResult rests = fixture.engine->add_relationship(fixture.context(), logical);
    FT_CHECK(rests.accepted());
    RemoveNodeRequest remove;
    remove.node = pair.a;
    remove.cascade_relationships = true;
    FT_CHECK(fixture.engine->remove_node(fixture.context(), remove).accepted());
    FT_CHECK(!fixture.engine->edge(*rests.edge)->supported_by.has_value());
    FT_CHECK_EQ(lifecycle_of(*fixture.engine, *rests.edge), LifecycleState::RevalidationRequired);
    FT_CHECK(fixture.engine->validate().valid);
}

FT_TEST(contract, an_endpoint_is_bound_to_the_generation_the_registry_holds) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const TopologyNodeId id = fixture.add_node("ent-x", NodeClass::Switch);
    static_cast<void>(fixture.directory->bump_generation("ent-x", EntityGeneration{3}));
    ReplaceEndpointGenerationRequest replace;
    replace.node = id;
    replace.new_entity_generation = EntityGeneration{0};
    FT_CHECK(!fixture.engine->replace_endpoint_generation(fixture.context(), replace).accepted());
    replace.new_entity_generation = EntityGeneration{7};
    FT_CHECK_EQ(fixture.engine->replace_endpoint_generation(fixture.context(), replace).status.outcome(),
                Outcome::StaleEntityGeneration);
    replace.new_entity_generation = EntityGeneration{3};
    FT_CHECK(fixture.engine->replace_endpoint_generation(fixture.context(), replace).accepted());
    replace.new_entity_generation = EntityGeneration{2};
    FT_CHECK_EQ(fixture.engine->replace_endpoint_generation(fixture.context(), replace).status.outcome(),
                Outcome::StaleEntityGeneration);
    FT_CHECK_EQ(copy_of(fixture.engine->node(id)->entity_generation), EntityGeneration{3});
}

FT_TEST(contract, a_superseded_relationship_keeps_its_successor) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Pair pair = two_ports(fixture);
    const TopologyNodeId c = fixture.add_node("ent-c", NodeClass::PhysicalPort);
    const TopologyEdgeId first = fixture.add_edge(RelationClass::ConnectedTo, pair.a, c);
    const TopologyEdgeId second = fixture.add_edge(RelationClass::ConnectedTo, pair.b, c);
    SupersedeRequest request;
    request.edge = pair.edge;
    request.replacement = first;
    const MutationResult result = fixture.engine->supersede_relationship(fixture.context(), request);
    FT_CHECK(result.accepted());
    bool described = false;
    for (const DiffEntry& entry : result.diff.entries) {
        described = described || (entry.kind == DiffKind::EdgeSuperseded && entry.before == "CURRENT");
    }
    FT_CHECK(described);
    request.replacement = second;
    FT_CHECK(!fixture.engine->supersede_relationship(fixture.context(), request).accepted());
    FT_CHECK_EQ(copy_of(*fixture.engine->edge(pair.edge)->superseded_by), first);
}

FT_TEST(contract, a_replayed_attempt_is_not_applied_again) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Pair pair = two_ports(fixture);
    AuthorityContext context = fixture.context();
    context.attempt = MutationAttemptId::from_trusted("try-1");
    RetireRequest retire;
    retire.edge = pair.edge;
    FT_CHECK_EQ(fixture.engine->retire_relationship(context, retire).status.outcome(), Outcome::Committed);
    const TopologyGeneration after = fixture.engine->generation();
    retire.expected_generation = TopologyGeneration{after.value() - 1};
    FT_CHECK_EQ(fixture.engine->retire_relationship(context, retire).status.outcome(), Outcome::Idempotent);
    FT_CHECK_EQ(fixture.engine->generation(), after);
}

FT_TEST(contract, an_attempt_names_one_request) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    static_cast<void>(fixture.add_entity("ent-a", EntityClass::Switch));
    static_cast<void>(fixture.add_entity("ent-b", EntityClass::Switch));
    AuthorityContext context = fixture.context();
    context.attempt = MutationAttemptId::from_trusted("try-1");
    AddNodeRequest request;
    request.entity_id = "ent-a";
    request.node_class = NodeClass::Switch;
    request.domain = fixture.domain;
    FT_CHECK(fixture.engine->add_node(context, request).accepted());
    request.entity_id = "ent-b";
    FT_CHECK_EQ(fixture.engine->add_node(context, request).status.outcome(), Outcome::Conflict);
    FT_CHECK(!fixture.engine->node_for_entity("ent-b").has_value());
}

FT_TEST(contract, node_changes_carry_a_digest) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    static_cast<void>(fixture.add_entity("ent-a", EntityClass::Switch));
    AddNodeRequest request;
    request.entity_id = "ent-a";
    request.node_class = NodeClass::Switch;
    request.domain = fixture.domain;
    const MutationResult added = fixture.engine->add_node(fixture.context(), request);
    FT_CHECK(added.accepted());
    FT_CHECK_EQ(added.diff.digest, sha256_hex(added.diff.render()));
}

FT_TEST(contract, the_last_witness_is_the_one_that_counts) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Pair pair = two_ports(fixture);
    const AuthorityContext second = join(*fixture.engine, "second", fixture.domain);
    AddRelationshipRequest request;
    request.relation = RelationClass::ConnectedTo;
    request.from = pair.a;
    request.to = pair.b;
    request.domain = fixture.domain;
    request.evidence_generation = EvidenceGeneration{9};
    FT_CHECK(fixture.engine->add_relationship(second, request).accepted());
    FT_CHECK_EQ(copy_of(fixture.engine->edge(pair.edge)->provenance.publisher), second.publisher);
    static_cast<void>(fixture.engine->fence_boot(second.worker_boot, "died"));
    FT_CHECK_EQ(lifecycle_of(*fixture.engine, pair.edge), LifecycleState::RevalidationRequired);
}

FT_TEST(contract, a_new_incarnation_demotes_what_the_old_one_asserted) {
    ft_test::Fixture fixture = ft_test::make_fixture();
    const Pair pair = two_ports(fixture);
    static_cast<void>(join(*fixture.engine, "test", fixture.domain, GrantMode::AuthoritativeWrite, "test-2"));
    FT_CHECK_EQ(lifecycle_of(*fixture.engine, pair.edge), LifecycleState::RevalidationRequired);
}

FT_TEST(contract, the_edge_bound_holds_for_single_relationships) {
    ft_test::Fixture fixture;
    fixture.directory = std::make_shared<InMemoryEntityDirectory>();
    TopologyEngineOptions options;
    options.directory = fixture.directory;
    options.limits.max_edges = 1;
    fixture.engine = std::make_unique<TopologyEngine>(options);
    define(*fixture.engine, fixture.domain);
    static_cast<void>(join(*fixture.engine, "test", fixture.domain, GrantMode::AuthoritativeWrite, "test-1"));
    const Pair pair = two_ports(fixture);
    const TopologyNodeId c = fixture.add_node("ent-c", NodeClass::PhysicalPort);
    AddRelationshipRequest request;
    request.relation = RelationClass::ConnectedTo;
    request.from = pair.a;
    request.to = c;
    request.domain = fixture.domain;
    FT_CHECK_EQ(fixture.engine->add_relationship(fixture.context(), request).status.outcome(),
                Outcome::ResourceLimit);
}

// ---------------------------------------------------------------------------
// Durability and recovery
// ---------------------------------------------------------------------------

FT_TEST(contract, manual_persistence_writes_only_when_asked) {
    const TempDirectory temp("manual");
    const std::string path = temp.file("state.ftstate");
    ft_test::Fixture fixture = durable_fixture(path, PersistenceMode::Manual);
    static_cast<void>(two_ports(fixture));
    FT_CHECK(!std::filesystem::exists(path));
    FT_CHECK_EQ(fixture.engine->save().outcome(), Outcome::Ok);
    FT_CHECK(std::filesystem::exists(path));
}

FT_TEST(contract, an_image_that_cannot_be_read_is_never_replaced) {
    const TempDirectory temp("unreadable");
    const std::string path = temp.file("state.ftstate");
    const std::string damaged(400, 'x');
    write_all(path, damaged);
    const auto directory = std::make_shared<InMemoryEntityDirectory>();
    LoadReport report;
    const std::unique_ptr<TopologyEngine> engine = TopologyEngine::open(durable(directory, path), report);
    FT_CHECK(!report.loaded);
    define(*engine, kOther);
    static_cast<void>(engine->save());
    FT_CHECK(read_all(path) == damaged);
}

FT_TEST(contract, a_definition_is_durable_at_once) {
    const TempDirectory temp("definition");
    const std::string path = temp.file("state.ftstate");
    const auto directory = std::make_shared<InMemoryEntityDirectory>();
    {
        TopologyEngine engine(durable(directory, path));
        define(engine, kOther);
    }
    LoadReport report;
    const std::unique_ptr<TopologyEngine> engine = TopologyEngine::open(durable(directory, path), report);
    FT_CHECK(engine->domain(kOther).has_value());
}

FT_TEST(contract, a_fence_is_durable_at_once) {
    const TempDirectory temp("fence");
    const std::string path = temp.file("state.ftstate");
    const auto directory = std::make_shared<InMemoryEntityDirectory>();
    const WorkerBootId dead = WorkerBootId::from_trusted("boot-dead");
    {
        TopologyEngine engine(durable(directory, path));
        define(engine, kOther);
        static_cast<void>(engine.fence_boot(dead, "died", true));
    }
    LoadReport report;
    const std::unique_ptr<TopologyEngine> engine = TopologyEngine::open(durable(directory, path), report);
    FT_CHECK(report.loaded);
    PublisherRegistration registration;
    registration.publisher = PublisherId::from_trusted("pub-back");
    registration.worker_boot = dead;
    registration.coordinator_epoch = engine->coordinator_epoch();
    registration.grants.push_back(ScopeGrant{kOther, GrantMode::IncrementalWrite});
    FT_CHECK_EQ(engine->register_publisher(registration).outcome(), Outcome::StaleWorkerBoot);
}

FT_TEST(contract, every_start_has_an_epoch_of_its_own) {
    const TempDirectory temp("epoch");
    const std::string path = temp.file("state.ftstate");
    const auto directory = std::make_shared<InMemoryEntityDirectory>();
    CoordinatorEpoch last;
    {
        TopologyEngine engine(durable(directory, path));
        define(engine, kOther);
        FT_CHECK_EQ(engine.save().outcome(), Outcome::Ok);
        last = engine.advance_coordinator_epoch("test");
    }
    for (int start = 0; start < 3; ++start) {
        LoadReport report;
        const std::unique_ptr<TopologyEngine> engine = TopologyEngine::open(durable(directory, path), report);
        FT_CHECK(report.loaded);
        FT_CHECK(last < engine->coordinator_epoch());
        last = engine->coordinator_epoch();
    }
}

FT_TEST(contract, recovery_marks_nodes_the_registry_left_behind) {
    const TempDirectory temp("registry");
    const std::string path = temp.file("state.ftstate");
    ft_test::Fixture fixture = durable_fixture(path);
    const Pair pair = two_ports(fixture);
    static_cast<void>(fixture.directory->retire("ent-a"));
    static_cast<void>(fixture.directory->bump_generation("ent-b", EntityGeneration{4}));
    fixture.engine.reset();

    LoadReport report;
    fixture.engine = TopologyEngine::open(durable(fixture.directory, path), report);
    FT_CHECK(report.loaded);
    FT_CHECK_EQ(report.revalidation_required_nodes, std::size_t{2});
    FT_CHECK_EQ(copy_of(fixture.engine->node(pair.a)->lifecycle), LifecycleState::RevalidationRequired);

    // Bound to the generation the registry holds now, the endpoint is current again.
    static_cast<void>(join(*fixture.engine, "test", fixture.domain, GrantMode::AuthoritativeWrite, "test-9"));
    fixture.boot = WorkerBootId::from_trusted("boot-test-9");
    ReplaceEndpointGenerationRequest replace;
    replace.node = pair.b;
    replace.new_entity_generation = EntityGeneration{4};
    FT_CHECK(fixture.engine->replace_endpoint_generation(fixture.context(), replace).accepted());
    FT_CHECK_EQ(copy_of(fixture.engine->node(pair.b)->lifecycle), LifecycleState::Current);
}

FT_TEST(contract, a_retired_node_stays_retired_through_recovery) {
    const TempDirectory temp("retired");
    const std::string path = temp.file("state.ftstate");
    ft_test::Fixture fixture = durable_fixture(path);
    const Pair pair = two_ports(fixture);
    RetireRequest retire;
    retire.edge = pair.edge;
    FT_CHECK(fixture.engine->retire_relationship(fixture.context(), retire).accepted());
    // The retired relationship still names both nodes, so the snapshot retires them.
    FT_CHECK(fixture.engine
                 ->publish(fixture.context(), publication("pub-1", PublicationMode::AuthoritativeSnapshot))
                 .committed());
    FT_CHECK_EQ(copy_of(fixture.engine->node(pair.a)->lifecycle), LifecycleState::Retired);
    static_cast<void>(fixture.directory->bump_generation("ent-a", EntityGeneration{2}));
    fixture.engine.reset();
    LoadReport report;
    fixture.engine = TopologyEngine::open(durable(fixture.directory, path), report);
    FT_CHECK(report.loaded);
    FT_CHECK_EQ(copy_of(fixture.engine->node(pair.a)->lifecycle), LifecycleState::Retired);
}

FT_TEST(contract, an_image_that_names_an_undefined_scope_is_refused) {
    const TempDirectory temp("scope");
    const std::string path = temp.file("state.ftstate");
    ft_test::Fixture fixture = durable_fixture(path);
    static_cast<void>(two_ports(fixture));
    FT_CHECK_EQ(fixture.engine->save().outcome(), Outcome::Ok);

    // Rename the definition and nothing else, then seal the image again.
    std::string payload = read_all(path).substr(kPersistenceHeaderBytes);
    const std::string name = "dom-test";
    const std::size_t definition = payload.rfind(name);
    FT_CHECK(definition != std::string::npos);
    payload.replace(definition, name.size(), "dom-tesu");
    RecordWriter header(64);
    header.blob("FTSTATE1");
    header.u32(kPersistenceFormatVersion);
    header.u64(payload.size());
    header.u32(crc32(payload));
    header.blob(sha256_raw(payload));
    write_all(path, header.take() + payload);

    LoadReport report;
    static_cast<void>(TopologyEngine::open(durable(fixture.directory, path), report));
    FT_CHECK(!report.loaded);
    FT_CHECK_EQ(report.status.outcome(), Outcome::PersistenceCorruption);
}

// ---------------------------------------------------------------------------
// Coordinator runtime
// ---------------------------------------------------------------------------

namespace {

runtime::CoordinatorOptions served(const std::shared_ptr<InMemoryEntityDirectory>& directory,
                                   GrantMode policy = GrantMode::AuthoritativeWrite) {
    runtime::CoordinatorOptions options;
    options.engine.directory = directory;
    options.poll_interval_ms = 10;
    DomainDefinition definition;
    definition.id = kOther;
    definition.kind = ScopeKind::AdministrativeDomain;
    options.domains.push_back(definition);
    options.grant_policy.push_back(ScopeGrant{kOther, policy});
    return options;
}

runtime::PublisherClientOptions caller(std::uint16_t port, const std::string& name, bool observer = false) {
    runtime::PublisherClientOptions options;
    options.port = port;
    options.publisher = PublisherId::from_trusted("pub-" + name);
    options.worker_boot = WorkerBootId::from_trusted("boot-" + name);
    options.observer = observer;
    if (!observer) {
        options.requested_grants.push_back(ScopeGrant{kOther, GrantMode::AuthoritativeWrite});
    }
    return options;
}

/// Send one message as raw bytes behind the frame header.
template <class Message>
std::string encoded(const Message& message) {
    RecordWriter writer(256);
    encode_message(message, writer);
    return writer.take();
}

}  // namespace

FT_TEST(contract, finished_sessions_leave_room_for_new_ones) {
    runtime::CoordinatorOptions options = served(std::make_shared<InMemoryEntityDirectory>());
    options.max_sessions = 2;
    runtime::TopologyCoordinator coordinator(options);
    FT_CHECK_EQ(coordinator.start().outcome(), Outcome::Committed);
    for (int round = 0; round < 6; ++round) {
        runtime::PublisherClient client(caller(coordinator.port(), "round-" + std::to_string(round)));
        WelcomeMessage welcome;
        const Status status = client.connect_and_register(welcome);
        if (!outcome_is_success(status.outcome())) {
            FT_FAIL(status.one_line());
        }
        client.close();
        while (coordinator.active_session_count() != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    coordinator.stop();
}

FT_TEST(contract, a_shutdown_request_ends_the_coordinator) {
    runtime::TopologyCoordinator coordinator(served(std::make_shared<InMemoryEntityDirectory>()));
    FT_CHECK_EQ(coordinator.start().outcome(), Outcome::Committed);
    runtime::PublisherClient client(caller(coordinator.port(), "last"));
    WelcomeMessage welcome;
    FT_CHECK(outcome_is_success(client.connect_and_register(welcome).outcome()));
    FT_CHECK(outcome_is_success(client.request_shutdown("test", true).outcome()));
    while (coordinator.running()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    coordinator.stop();
    FT_CHECK_EQ(coordinator.session_count(), std::size_t{0});
}

FT_TEST(contract, the_welcome_names_the_authority_that_was_granted) {
    runtime::TopologyCoordinator coordinator(
        served(std::make_shared<InMemoryEntityDirectory>(), GrantMode::IncrementalWrite));
    FT_CHECK_EQ(coordinator.start().outcome(), Outcome::Committed);
    runtime::PublisherClient client(caller(coordinator.port(), "eager"));
    WelcomeMessage welcome;
    FT_CHECK(outcome_is_success(client.connect_and_register(welcome).outcome()));
    FT_CHECK_EQ(welcome.granted.size(), std::size_t{1});
    FT_CHECK_EQ(welcome.granted.front().mode, GrantMode::IncrementalWrite);
    client.close();
    coordinator.stop();
}

FT_TEST(contract, a_listing_is_as_long_as_the_topology) {
    const auto directory = std::make_shared<InMemoryEntityDirectory>();
    runtime::TopologyCoordinator coordinator(served(directory));
    FT_CHECK_EQ(coordinator.start().outcome(), Outcome::Committed);
    Publication value = publication("pub-1", PublicationMode::AuthoritativeSnapshot, kOther);
    for (int index = 0; index < 200; ++index) {
        EntityRecord record;
        record.entity_id = "ent-" + std::to_string(index);
        record.entity_class = EntityClass::Switch;
        record.generation = EntityGeneration{1};
        static_cast<void>(directory->add(record));
        value.nodes.push_back(seen(TopologyNodeId{}, record.entity_id, NodeClass::Switch));
    }
    runtime::PublisherClient client(caller(coordinator.port(), "many"));
    WelcomeMessage welcome;
    FT_CHECK(outcome_is_success(client.connect_and_register(welcome).outcome()));
    PublishResultMessage published;
    FT_CHECK_EQ(client.publish(value, published).outcome(), Outcome::Committed);
    QueryResultMessage answer;
    FT_CHECK(outcome_is_success(client.query("nodes", "", answer).outcome()));
    FT_CHECK(answer.text.find("ent-199") != std::string::npos);
    client.close();
    coordinator.stop();
}

FT_TEST(contract, a_coordinator_does_not_start_without_its_state) {
    const TempDirectory temp("coordinator");
    const std::string path = temp.file("state.ftstate");
    write_all(path, std::string(400, 'x'));
    runtime::CoordinatorOptions options = served(std::make_shared<InMemoryEntityDirectory>());
    options.engine.persistence_path = path;
    options.engine.persistence_mode = PersistenceMode::Immediate;
    runtime::TopologyCoordinator coordinator(options);
    FT_CHECK(!outcome_is_success(coordinator.start().outcome()));
    FT_CHECK(read_all(path) == std::string(400, 'x'));
}

FT_TEST(contract, a_coordinator_continues_from_its_state) {
    const TempDirectory temp("continue");
    const std::string path = temp.file("state.ftstate");
    ft_test::Fixture fixture = durable_fixture(path);
    static_cast<void>(two_ports(fixture));
    fixture.engine.reset();
    runtime::CoordinatorOptions options = served(fixture.directory);
    options.engine.persistence_path = path;
    options.engine.persistence_mode = PersistenceMode::Immediate;
    const runtime::TopologyCoordinator coordinator(options);
    FT_CHECK_EQ(coordinator.engine().node_count(), std::size_t{2});
}

FT_TEST(contract, a_message_with_bytes_behind_it_is_refused) {
    runtime::TopologyCoordinator coordinator(served(std::make_shared<InMemoryEntityDirectory>()));
    FT_CHECK_EQ(coordinator.start().outcome(), Outcome::Committed);
    runtime::FrameTransport peer;
    std::string error;
    FT_CHECK(peer.connect_to("127.0.0.1", coordinator.port(), error));
    HelloMessage hello;
    hello.publisher = PublisherId::from_trusted("pub-odd");
    hello.worker_boot = WorkerBootId::from_trusted("boot-odd");
    FT_CHECK(peer.send(MessageType::Hello, 0, encoded(hello) + "more", error));
    runtime::ReceivedFrame frame;
    runtime::ReceiveOutcome outcome = runtime::ReceiveOutcome::Idle;
    while (outcome == runtime::ReceiveOutcome::Idle) {
        outcome = peer.receive(frame, error);
    }
    FT_CHECK(outcome == runtime::ReceiveOutcome::Frame);
    FT_CHECK(frame.header.type == MessageType::ErrorReport);
    peer.close();
    coordinator.stop();
}

FT_TEST(contract, an_unexpected_answer_ends_the_connection) {
    runtime::FrameTransport listener;
    std::string error;
    FT_CHECK(listener.listen("127.0.0.1", 0, error));
    std::thread server([&listener] {
        std::string failure;
        bool timed_out = false;
        std::optional<runtime::FrameTransport> peer;
        while (!peer.has_value()) {
            peer = listener.accept_client(failure, timed_out);
        }
        const auto next = [&] {
            runtime::ReceivedFrame frame;
            while (peer->receive(frame, failure) == runtime::ReceiveOutcome::Idle) {
            }
        };
        next();
        WelcomeMessage welcome;
        welcome.accepted = true;
        welcome.reason.set_outcome(Outcome::Committed).set_code("test.welcome");
        static_cast<void>(peer->send(MessageType::Welcome, 0, encoded(welcome), failure));
        next();
        static_cast<void>(peer->send(MessageType::Heartbeat, 0, encoded(HeartbeatMessage{}), failure));
        next();
    });
    runtime::PublisherClient client(caller(listener.local_port(), "confused"));
    WelcomeMessage welcome;
    const bool registered = outcome_is_success(client.connect_and_register(welcome).outcome());
    QueryResultMessage answer;
    const bool answered = outcome_is_success(client.query("nodes", "", answer).outcome());
    const bool connected = client.connected();
    client.close();
    server.join();
    FT_CHECK(registered);
    FT_CHECK(!answered);
    FT_CHECK(!connected);
}

FT_TEST(contract, a_peer_that_does_not_read_cannot_hold_the_coordinator) {
    const auto directory = std::make_shared<InMemoryEntityDirectory>();
    runtime::TopologyCoordinator coordinator(served(directory));
    const AuthorityContext context = [&] {
        static_cast<void>(coordinator.configure_authority());
        return join(coordinator.engine(), "local", kOther);
    }();
    Publication value = publication("pub-1", PublicationMode::AuthoritativeSnapshot, kOther);
    for (int index = 0; index < 3000; ++index) {
        EntityRecord record;
        record.entity_id = "ent-" + std::to_string(index);
        record.entity_class = EntityClass::Switch;
        record.generation = EntityGeneration{1};
        static_cast<void>(directory->add(record));
        value.nodes.push_back(seen(TopologyNodeId{}, record.entity_id, NodeClass::Switch));
    }
    FT_CHECK(coordinator.engine().publish(context, value).committed());
    FT_CHECK_EQ(coordinator.start().outcome(), Outcome::Committed);

    runtime::FrameTransport peer;
    std::string error;
    FT_CHECK(peer.connect_to("127.0.0.1", coordinator.port(), error));
    HelloMessage hello;
    hello.publisher = PublisherId::from_trusted("pub-deaf");
    hello.worker_boot = WorkerBootId::from_trusted("boot-deaf");
    hello.observer = true;
    FT_CHECK(peer.send(MessageType::Hello, 0, encoded(hello), error));
    QueryMessage query;
    query.query = "nodes";
    for (int index = 0; index < 60; ++index) {
        FT_CHECK(peer.send(MessageType::Query, 0, encoded(query), error));
    }
    // The answers fill every buffer on the way; the session gets no further from then on.
    std::string before;
    for (int quiet = 0; quiet < 20;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const std::vector<std::string> now = coordinator.session_descriptions();
        const std::string text = now.empty() ? std::string() : now.front();
        quiet = text == before && !text.empty() ? quiet + 1 : 0;
        before = text;
    }
    coordinator.stop();
    FT_CHECK_EQ(coordinator.session_count(), std::size_t{0});
    peer.close();
}
