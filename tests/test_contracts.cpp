// Coherence Observatory 1.0.0
// Copyright 2026 Summon Software Labs.
// Apache License 2.0 -- see LICENSE.
//
// Contracts of the in-process runtime: replay protection, publisher authority,
// durable state, counters, generations and analysis.
#include "test_framework.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "coherence/backend.hpp"
#include "coherence/backends/imported_trace.hpp"
#include "coherence/observatory.hpp"

namespace {

using namespace sol::coherence;

class StateFile {
 public:
  explicit StateFile(const char* name)
      : path_(cotest::work_directory() / (std::string("cohobs-contract-") + name)) {
    remove();
  }
  ~StateFile() { remove(); }
  StateFile(const StateFile&) = delete;
  StateFile& operator=(const StateFile&) = delete;
  const std::filesystem::path& path() const { return path_; }

 private:
  void remove() const {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }
  std::filesystem::path path_;
};

Result<PublisherView> enrol(Observatory& observatory, const std::string& id, std::uint64_t boot) {
  PublisherRegistration registration;
  registration.id = PublisherId{id};
  registration.boot = PublisherBootId{boot};
  return observatory.register_publisher(registration);
}

Observation numbered(Observatory& observatory, const std::string& publisher, std::uint64_t boot,
                     std::uint64_t sequence) {
  Observation observation =
      cotest::exact_observation(0, EventType::RemoteRead, static_cast<Nanos>(sequence * 10));
  observation.source_publisher = PublisherId{publisher};
  observation.publisher_boot = PublisherBootId{boot};
  observation.coordinator_epoch = observatory.coordinator_epoch();
  observation.topology_generation = observatory.topology_generation();
  observation.evidence_generation = EvidenceGeneration{1};
  observation.event_id = CoherenceEventId{sequence};
  observation.sequence = EventSequence{sequence};
  return observation;
}

IngestionOutcome offer(Observatory& observatory, const std::string& publisher,
                       std::uint64_t boot, std::uint64_t sequence) {
  return observatory.ingest(numbered(observatory, publisher, boot, sequence)).value();
}

CounterPublication sample(CounterKind kind, std::uint64_t raw, std::uint64_t sequence) {
  CounterPublication publication;
  publication.counter = CounterId{"ctr.contract"};
  publication.mapped_type = EventType::RemoteRead;
  publication.kind = kind;
  publication.scope = CounterScope::PerDevice;
  publication.generation = CounterGeneration{1};
  publication.raw_value = raw;
  publication.bytes_per_unit = 64;
  publication.sequence = EventSequence{sequence};
  publication.timestamp_ns = static_cast<Nanos>(sequence) * 1000;
  publication.provenance = Provenance::SyntheticBackend;
  publication.granularity = EvidenceGranularity::Device;
  publication.source = cotest::ref_accelerator("acc.a");
  return publication;
}

std::uint64_t counted_events(const Observatory& observatory) {
  return observatory.snapshot()->aggregates().observations_in(AggregateDimension::EventType);
}

// ---- Replay protection -------------------------------------------------

CO_TEST(contract_window_remembers_every_sequence_it_covers) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  CO_REQUIRE(enrol(observatory, "pub.window", 1).ok());
  const std::uint64_t high = 10000;
  offer(observatory, "pub.window", 1, 1);
  offer(observatory, "pub.window", 1, high);
  for (std::uint64_t late = high - Limits::kMaxSequenceWindow + 1; late < high; ++late) {
    offer(observatory, "pub.window", 1, late);
  }
  offer(observatory, "pub.window", 1, high + 1);
  const std::uint64_t before = counted_events(observatory);
  CO_CHECK(offer(observatory, "pub.window", 1, high).disposition ==
           IngestionDisposition::Duplicate);
  CO_CHECK_EQ(counted_events(observatory), before);
}

CO_TEST(contract_resumed_boot_keeps_the_ordering_rules) {
  const StateFile file("resumed.bin");
  Observatory source(cotest::test_options());
  cotest::register_test_topology(source);
  CO_REQUIRE(enrol(source, "pub.resumed", 7).ok());
  for (std::uint64_t i = 1; i <= 10; ++i) {
    offer(source, "pub.resumed", 7, i);
  }
  CO_REQUIRE(source.save_state(file.path()).ok());

  Observatory loaded(cotest::test_options());
  CO_REQUIRE(loaded.load_state(file.path()).ok());
  CO_REQUIRE(enrol(loaded, "pub.resumed", 7).ok());
  CO_CHECK(offer(loaded, "pub.resumed", 7, 10).code == ErrorCode::StaleSequence);
  CO_CHECK(offer(loaded, "pub.resumed", 7, 11).disposition == IngestionDisposition::Accepted);
  CO_CHECK(offer(loaded, "pub.resumed", 7, 13).disposition == IngestionDisposition::Accepted);
  CO_CHECK(offer(loaded, "pub.resumed", 7, 12).disposition == IngestionDisposition::AcceptedLate);
  CO_CHECK(offer(loaded, "pub.resumed", 7, 13).disposition == IngestionDisposition::Duplicate);

  // A fresh boot starts its own sequence space.
  CO_REQUIRE(enrol(loaded, "pub.resumed", 8).ok());
  CO_CHECK(offer(loaded, "pub.resumed", 8, 5).disposition == IngestionDisposition::Accepted);
  CO_CHECK(offer(loaded, "pub.resumed", 8, 3).disposition == IngestionDisposition::AcceptedLate);
}

CO_TEST(contract_second_restart_refuses_what_the_first_accepted) {
  const StateFile file("second.bin");
  Observatory first(cotest::test_options());
  cotest::register_test_topology(first);
  CO_REQUIRE(enrol(first, "pub.second", 7).ok());
  offer(first, "pub.second", 7, 10);
  CO_REQUIRE(first.save_state(file.path()).ok());

  Observatory second(cotest::test_options());
  CO_REQUIRE(second.load_state(file.path()).ok());
  CO_REQUIRE(enrol(second, "pub.second", 7).ok());
  offer(second, "pub.second", 7, 20);
  CO_REQUIRE(second.save_state(file.path()).ok());

  Observatory third(cotest::test_options());
  CO_REQUIRE(third.load_state(file.path()).ok());
  const Result<PublisherView> view = enrol(third, "pub.second", 7);
  CO_REQUIRE(view.ok());
  CO_CHECK_EQ(view.value().sequences.high_watermark.value(), std::uint64_t{20});
  CO_CHECK(offer(third, "pub.second", 7, 20).code == ErrorCode::StaleSequence);
}

// ---- Publisher authority -----------------------------------------------

CO_TEST(contract_refused_boot_leaves_the_current_publisher_alone) {
  Observatory observatory(cotest::test_options());
  CO_REQUIRE(enrol(observatory, "pub.boots", 1).ok());
  CO_REQUIRE(enrol(observatory, "pub.boots", 2).ok());
  const std::size_t stale = observatory.snapshot()->stale_evidence().size();
  CO_CHECK(enrol(observatory, "pub.boots", 1).code() == ErrorCode::StaleBoot);
  CO_CHECK_EQ(observatory.snapshot()->stale_evidence().size(), stale);
  CO_CHECK(enrol(observatory, "pub.boots", 2).ok());
}

CO_TEST(contract_replaced_boots_never_block_a_replacement) {
  Observatory observatory(cotest::test_options());
  bool admitted = true;
  for (std::uint64_t boot = 1; boot <= Limits::kMaxPublisherWatermarks + 50; ++boot) {
    admitted = admitted && enrol(observatory, "pub.many", boot).ok();
  }
  CO_CHECK(admitted);
  CO_CHECK(enrol(observatory, "pub.many", Limits::kMaxPublisherWatermarks + 49).code() ==
           ErrorCode::StaleBoot);
  CO_CHECK(observatory.loss_report().evicted_history_records > 0);
}

CO_TEST(contract_fenced_publishers_do_not_fill_the_registry) {
  Observatory observatory(cotest::test_options());
  for (std::size_t i = 0; i < Limits::kMaxPublisherCount; ++i) {
    CO_REQUIRE(enrol(observatory, "pub.slot." + std::to_string(i), 1).ok());
  }
  CO_CHECK(enrol(observatory, "pub.extra", 1).code() == ErrorCode::TooMany);
  CO_REQUIRE(observatory
                 .fence_publisher(PublisherId{"pub.slot.9"}, FenceReason::ConnectionClosed, "gone")
                 .ok());
  CO_CHECK(enrol(observatory, "pub.extra", 1).ok());
  CO_CHECK(enrol(observatory, "pub.slot.9", 1).code() == ErrorCode::StaleBoot);
}

CO_TEST(contract_a_fence_survives_the_restart) {
  const StateFile file("fence.bin");
  Observatory source(cotest::test_options());
  CO_REQUIRE(enrol(source, "pub.fenced", 5).ok());
  CO_REQUIRE(source.fence_publisher(PublisherId{"pub.fenced"}, FenceReason::Administrative, "no")
                 .ok());
  // Losing the connection afterwards does not soften the reason.
  const Result<PublisherView> again =
      source.fence_publisher(PublisherId{"pub.fenced"}, FenceReason::CoordinatorRestart, "stop");
  CO_REQUIRE(again.ok());
  CO_CHECK(again.value().fence_reason == FenceReason::Administrative);
  CO_REQUIRE(source.save_state(file.path()).ok());

  Observatory loaded(cotest::test_options());
  CO_REQUIRE(loaded.load_state(file.path()).ok());
  CO_CHECK(enrol(loaded, "pub.fenced", 5).code() == ErrorCode::StaleBoot);
  CO_CHECK(enrol(loaded, "pub.fenced", 6).ok());
}

CO_TEST(contract_a_restored_boot_cannot_replace_a_newer_one) {
  const StateFile file("older.bin");
  Observatory source(cotest::test_options());
  CO_REQUIRE(enrol(source, "pub.older", 5).ok());
  CO_REQUIRE(source.save_state(file.path()).ok());
  Observatory loaded(cotest::test_options());
  CO_REQUIRE(loaded.load_state(file.path()).ok());
  CO_REQUIRE(enrol(loaded, "pub.older", 6).ok());
  CO_CHECK(enrol(loaded, "pub.older", 5).code() == ErrorCode::StaleBoot);
  CO_CHECK_EQ(loaded.publisher(PublisherId{"pub.older"}).value().boot.value(), std::uint64_t{6});
}

// ---- Durable state -----------------------------------------------------

CO_TEST(contract_loading_never_moves_an_epoch_back) {
  const StateFile file("epoch.bin");
  Observatory source(cotest::test_options());
  CO_REQUIRE(source.save_state(file.path()).ok());
  ObservatoryOptions options = cotest::test_options();
  options.initial_coordinator_epoch = CoordinatorEpoch{9};
  Observatory running(options);
  running.reconcile_current_evidence();
  running.reconcile_current_evidence();
  running.reconcile_current_evidence();
  const ObservationEpoch observed = running.observation_epoch();
  CO_REQUIRE(running.load_state(file.path()).ok());
  CO_CHECK_EQ(running.coordinator_epoch().value(), std::uint64_t{10});
  CO_CHECK(running.observation_epoch().value() > observed.value());
}

CO_TEST(contract_what_was_registered_can_be_loaded_again) {
  const StateFile file("loadable.bin");
  Observatory source(cotest::test_options());
  cotest::register_test_topology(source);
  ProcessorRecord processor;
  processor.id = ProcessorId{"cpu.lost"};
  processor.node = NodeId{"node.absent"};
  processor.generation = DeviceGeneration{1};
  CO_CHECK(!source.register_processor(processor).ok());
  RegionRecord region;
  region.id = MemoryRegionId{"region.workload"};
  region.generation = MemoryRegionGeneration{1};
  region.workload = WorkloadId{std::string(200, 'w')};
  CO_CHECK(!source.register_region(region).ok());
  CO_CHECK(source.save_state(file.path()).ok());
  Observatory loaded(cotest::test_options());
  CO_CHECK(loaded.load_state(file.path()).ok());
}

CO_TEST(contract_capabilities_are_bounded_by_what_a_state_file_holds) {
  const StateFile file("capabilities.bin");
  Observatory source(cotest::test_options());
  bool refused = false;
  for (int i = 0; i < 300; ++i) {
    Capability capability;
    capability.key = "capability." + std::to_string(i);
    refused = !source.set_capability(capability).ok() || refused;
  }
  CO_CHECK(refused);
  CO_REQUIRE(source.save_state(file.path()).ok());
  Observatory loaded(cotest::test_options());
  CO_CHECK(loaded.load_state(file.path()).ok());
}

CO_TEST(contract_live_and_fenced_watermarks_fit_one_file) {
  const StateFile file("watermarks.bin");
  Observatory source(cotest::test_options());
  cotest::register_test_topology(source);
  for (std::uint64_t boot = 1; boot <= 200; ++boot) {
    CO_REQUIRE(enrol(source, "pub.churn", boot).ok());
  }
  for (int i = 0; i < 100; ++i) {
    CO_REQUIRE(enrol(source, "pub.live." + std::to_string(i), 1).ok());
    offer(source, "pub.live." + std::to_string(i), 1, 40);
  }
  CO_REQUIRE(source.save_state(file.path()).ok());
  Observatory loaded(cotest::test_options());
  CO_REQUIRE(loaded.load_state(file.path()).ok());
  std::uint64_t restored = 0;
  for (int i = 0; i < 100; ++i) {
    const Result<PublisherView> view = enrol(loaded, "pub.live." + std::to_string(i), 1);
    if (view.ok() && view.value().sequences.high_watermark.value() == 40) {
      ++restored;
    }
  }
  CO_CHECK_EQ(restored, std::uint64_t{100});
}

CO_TEST(contract_a_long_display_name_does_not_ruin_the_state_file) {
  const StateFile file("display.bin");
  ObservatoryOptions options = cotest::test_options();
  options.display_name = std::string(300, 'n');
  Observatory source(options);
  cotest::register_test_topology(source);
  CO_REQUIRE(source.save_state(file.path()).ok());
  Observatory loaded(cotest::test_options());
  CO_CHECK(loaded.load_state(file.path()).ok());
  CO_CHECK_EQ(loaded.snapshot()->regions().size(), std::size_t{4});
}

CO_TEST(contract_an_unreadable_state_is_never_saved_over_a_good_one) {
  const StateFile file("keep.bin");
  Observatory good(cotest::test_options());
  cotest::register_test_topology(good);
  CO_REQUIRE(good.save_state(file.path()).ok());
  ObservatoryOptions options = cotest::test_options();
  options.observer_id = ObserverId{"not an identity"};
  Observatory bad(options);
  CO_CHECK(!bad.save_state(file.path()).ok());
  Observatory loaded(cotest::test_options());
  CO_REQUIRE(loaded.load_state(file.path()).ok());
  CO_CHECK_EQ(loaded.snapshot()->regions().size(), std::size_t{4});
}

CO_TEST(contract_fingerprint_covers_every_registration) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  const std::uint64_t before = observatory.state_fingerprint();
  RegionRecord region;
  region.id = MemoryRegionId{"region.test.0"};
  region.generation = MemoryRegionGeneration{2};
  CO_REQUIRE(observatory.register_region(region).ok());
  const std::uint64_t replaced = observatory.state_fingerprint();
  CO_CHECK(replaced != before);
  NodeRecord node;
  node.id = NodeId{"node.second"};
  CO_REQUIRE(observatory.register_node(node).ok());
  CO_CHECK(observatory.state_fingerprint() != replaced);
}

// ---- Counters ----------------------------------------------------------

CO_TEST(contract_a_refused_counter_sample_consumes_nothing) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  CounterPublication wide = sample(CounterKind::Absolute, 300, 1);
  wide.width_bits = 8;
  const std::uint64_t before = observatory.state_fingerprint();
  CO_CHECK(host->publish_counter(wide).code() == ErrorCode::OutOfRange);
  CO_CHECK_EQ(observatory.state_fingerprint(), before);
  wide.raw_value = 30;
  const Result<CounterOutcome> corrected = host->publish_counter(wide);
  CO_REQUIRE(corrected.ok());
  CO_CHECK(corrected.value().accepted);
}

CO_TEST(contract_a_late_counter_sample_is_not_counted_twice) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  std::uint64_t total = 0;
  for (const auto& step : std::vector<std::pair<std::uint64_t, std::uint64_t>>{
           {1, 100}, {3, 300}, {2, 200}, {4, 400}}) {
    const Result<CounterOutcome> outcome =
        host->publish_counter(sample(CounterKind::Absolute, step.second, step.first));
    CO_REQUIRE(outcome.ok());
    CO_CHECK(outcome.value().accepted);
    CO_CHECK(!outcome.value().discontinuity);
    total += outcome.value().delta;
  }
  CO_CHECK_EQ(total, std::uint64_t{300});
}

CO_TEST(contract_counter_samples_conflict_on_any_different_content) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  const CounterPublication first = sample(CounterKind::Delta, 5, 1);
  CO_REQUIRE(host->publish_counter(first).ok());
  const Result<CounterOutcome> same = host->publish_counter(first);
  CO_REQUIRE(same.ok());
  CO_CHECK(!same.value().accepted);
  CounterPublication other = first;
  other.generation = CounterGeneration{2};
  CO_CHECK(host->publish_counter(other).code() == ErrorCode::Conflict);
}

CO_TEST(contract_counter_references_are_validated) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  CounterPublication workload = sample(CounterKind::Delta, 5, 1);
  workload.workload = WorkloadId{"not an identity"};
  CO_CHECK(!host->publish_counter(workload).ok());
  CounterPublication source = sample(CounterKind::Delta, 5, 1);
  source.source->generation = 0;
  CO_CHECK(!host->publish_counter(source).ok());
  CounterPublication unknown = sample(CounterKind::Delta, 5, 1);
  unknown.mapped_type = EventType::UnknownCoherenceEvent;
  CO_CHECK(!host->publish_counter(unknown).ok());
  CO_REQUIRE(unknown.metadata.add("backend.event", "vendor.event").ok());
  CO_CHECK(host->publish_counter(unknown).ok());
}

// ---- Generations -------------------------------------------------------

CO_TEST(contract_a_replacement_region_does_not_inherit_evidence) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  for (int i = 0; i < 10; ++i) {
    host->publish(cotest::exact_observation(0, EventType::RemoteRead, 1000 + i));
  }
  const MemoryRegionId id{"region.test.0"};
  CO_CHECK(observatory.attribute_region(id).value().exact());
  RegionRecord replacement;
  replacement.id = id;
  replacement.generation = MemoryRegionGeneration{2};
  CO_REQUIRE(observatory.register_region(replacement).ok());
  const Result<AttributionResult> attribution = observatory.attribute_region(id);
  CO_REQUIRE(attribution.ok());
  CO_CHECK(attribution.value().outcome == AttributionOutcome::Unattributed);
  CO_CHECK_EQ(observatory.analyze_region(id).value().observations, std::uint64_t{0});
  CO_CHECK(observatory.snapshot()->stale_evidence().back().region == id);
}

CO_TEST(contract_stale_evidence_enters_no_analysis) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  CO_REQUIRE(observatory
                 .retire_region(MemoryRegionId{"region.test.0"}, MemoryRegionGeneration{1}, "over")
                 .ok());
  for (int i = 0; i < 16; ++i) {
    host->publish(cotest::exact_observation(0, EventType::Invalidation, 1000 + i));
    host->publish(cotest::exact_observation(0, EventType::RemoteRead, 2000 + i));
  }
  CO_CHECK(observatory.invalidation_analysis().value().empty());
  CO_CHECK(observatory.remote_access().value().empty());
}

CO_TEST(contract_a_link_describes_one_generation_of_its_ends) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  AcceleratorRecord replacement;
  replacement.id = AcceleratorId{"acc.a"};
  replacement.generation = DeviceGeneration{2};
  CO_REQUIRE(observatory.register_accelerator(replacement).ok());
  Observation observation =
      cotest::authorized(observatory, "pub.test.1", 1,
                         cotest::exact_observation(0, EventType::RemoteRead, 1000));
  observation.source->generation = 2;
  CO_CHECK(!observatory.attribute(observation).value().locality_established);
  TopologyLink link;
  link.from = *observation.source;
  link.to = *observation.target;
  link.locality = Locality::RemoteAccelerator;
  CO_REQUIRE(observatory.set_topology_link(link).ok());
  const Result<AttributionResult> attribution = observatory.attribute(observation);
  CO_REQUIRE(attribution.ok());
  CO_CHECK(attribution.value().locality == Locality::RemoteAccelerator);
}

CO_TEST(contract_a_changed_link_is_a_new_topology) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  const TopologyGeneration before = observatory.topology_generation();
  TopologyLink link;
  link.from = cotest::ref_accelerator("acc.a");
  link.to = cotest::ref_domain("md.host.a");
  link.locality = Locality::LocalAccelerator;
  CO_REQUIRE(observatory.set_topology_link(link).ok());
  CO_CHECK(observatory.topology_generation() == before);
  link.locality = Locality::RemoteAccelerator;
  CO_REQUIRE(observatory.set_topology_link(link).ok());
  CO_CHECK(observatory.topology_generation() > before);
}

CO_TEST(contract_locality_out_of_range_is_refused) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  Observation observation = cotest::exact_observation(0, EventType::RemoteRead, 1000);
  observation.locality = static_cast<Locality>(kLocalityCount);
  observation.locality_declared = true;
  CO_CHECK(host->publish(observation).value().disposition == IngestionDisposition::Rejected);
}

// ---- Analysis ----------------------------------------------------------

void publish_transfers(LocalPublisherHost& host, int count, bool alternate) {
  for (int i = 0; i < count; ++i) {
    Observation observation =
        cotest::exact_observation(1, EventType::OwnershipTransfer, 1000 + i * 1000);
    const bool reversed = alternate && i % 2 == 1;
    observation.source = cotest::ref_accelerator(reversed ? "acc.b" : "acc.a");
    observation.target = cotest::ref_accelerator(reversed ? "acc.a" : "acc.b");
    host.publish(std::move(observation));
  }
}

CO_TEST(contract_one_way_transfers_are_not_ping_pong) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  publish_transfers(*host, 12, false);
  CO_CHECK(observatory.ping_pong().value().empty());
}

CO_TEST(contract_a_long_ping_pong_counts_every_transfer) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  publish_transfers(*host, 40, true);
  const std::vector<Finding> findings = observatory.ping_pong().value();
  CO_REQUIRE(findings.size() == 1);
  CO_CHECK_EQ(findings.front().alternations, std::uint64_t{39});
  CO_CHECK_EQ(findings.front().cost.ownership_transfers, std::uint64_t{40});
}

CO_TEST(contract_synthetic_evidence_stays_synthetic_in_every_row) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  for (int i = 0; i < 16; ++i) {
    host->publish(cotest::exact_observation(0, EventType::Invalidation, 1000 + i));
    host->publish(cotest::exact_observation(0, EventType::RemoteRead, 2000 + i));
  }
  const std::vector<InvalidationRow> invalidations = observatory.invalidation_analysis().value();
  CO_REQUIRE(invalidations.size() == 1);
  CO_CHECK(invalidations.front().reality == Reality::Synthetic);
  CO_CHECK_EQ(invalidations.front().burst_count, std::uint64_t{1});
  const std::vector<RemoteAccessRow> remote = observatory.remote_access().value();
  CO_REQUIRE(remote.size() == 1);
  CO_CHECK(remote.front().reality == Reality::Synthetic);
}

CO_TEST(contract_false_sharing_needs_several_writers_of_one_line) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  auto write = [&host](const char* source, const char* line, Nanos timestamp) {
    Observation observation =
        cotest::exact_observation(2, EventType::WriteExclusiveTransition, timestamp);
    observation.direction = AccessDirection::Write;
    observation.granularity = EvidenceGranularity::CacheLine;
    observation.source = cotest::ref_accelerator(source);
    if (line != nullptr) {
      observation.metadata.add("line.index", line);
    }
    host->publish(std::move(observation));
  };
  for (int i = 0; i < 8; ++i) {
    write("acc.a", "4", 1000 + i * 100);
    write("acc.a", nullptr, 1010 + i * 100);
    write("acc.b", nullptr, 1020 + i * 100);
    Observation invalidation = cotest::exact_observation(2, EventType::Invalidation, 1030 + i * 100);
    invalidation.granularity = EvidenceGranularity::CacheLine;
    host->publish(std::move(invalidation));
  }
  const std::vector<Finding> findings = observatory.false_sharing().value();
  CO_REQUIRE(!findings.empty());
  CO_CHECK(findings.front().contention != ContentionClass::CacheLineFalseSharingSupported);
  CO_CHECK(findings.front().reality == Reality::Synthetic);
}

CO_TEST(contract_local_traffic_is_no_cross_domain_hotspot) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  for (int i = 0; i < 8; ++i) {
    Observation observation = cotest::exact_observation(0, EventType::SharedRead, 1000 + i);
    observation.source = cotest::ref_processor("cpu.a");
    observation.locality = Locality::LocalNuma;
    observation.locality_declared = true;
    observation.bytes = 1u << 20;
    host->publish(std::move(observation));
  }
  const std::vector<Finding> findings = observatory.hotspots().value();
  CO_CHECK(std::none_of(findings.begin(), findings.end(),
                        [](const Finding& finding) { return finding.subject_kind == "locality"; }));
}

// ---- Batches and traces ------------------------------------------------

CO_TEST(contract_shedding_accepts_and_counts_the_overflow) {
  ObservatoryOptions options = cotest::test_options();
  options.max_pending_ingestion = 4;
  options.overflow_policy = OverflowPolicy::Shed;
  Observatory observatory(options);
  cotest::register_test_topology(observatory);
  CO_REQUIRE(enrol(observatory, "pub.shed", 1).ok());
  std::vector<Observation> batch;
  for (std::uint64_t i = 1; i <= 8; ++i) {
    batch.push_back(numbered(observatory, "pub.shed", 1, i));
  }
  const Result<BatchOutcome> outcome = observatory.ingest_batch(batch);
  CO_REQUIRE(outcome.ok());
  CO_CHECK_EQ(outcome.value().accepted, std::uint64_t{8});
  CO_CHECK_EQ(observatory.loss_report().backpressure_rejections, std::uint64_t{8});
  CO_CHECK_EQ(observatory.publisher(PublisherId{"pub.shed"}).value().accepted_batches,
              std::uint64_t{1});
}

CO_TEST(contract_a_host_batch_is_stamped_like_a_single_event) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  const Result<BatchOutcome> outcome = host->publish_batch(
      {cotest::exact_observation(0, EventType::RemoteRead, 10),
       cotest::exact_observation(1, EventType::RemoteRead, 20)});
  CO_REQUIRE(outcome.ok());
  CO_CHECK_EQ(outcome.value().accepted, std::uint64_t{2});
}

CO_TEST(contract_trace_counters_are_read_as_documented) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory, "pub.trace", Provenance::ImportedTrace);
  auto import = [&host](const std::string& line) {
    return import_trace_text(std::string(kTraceMagic) + "\n" + line + "\n", *host, host.get(),
                             true);
  };
  const std::string head = "counter ctr.trace REMOTE_READ DELTA ";
  CO_CHECK(import(head + "PER_REGION 64 1 10 64 IMPORTED_TRACE 100 - region.test.0").ok());
  CO_CHECK(import(head + "PER_DEVICE 64 1 10 64 IMPORTED_TRACE 200 ACCELERATOR:acc.a").ok());
  CO_CHECK(!import(head + "GLOBAL 4294967360 1 10 64 IMPORTED_TRACE 300 -").ok());
  CO_CHECK(!import(head + "GLOBAL 64 1 10 64 IMPORTED_TRACE 400 acc.a").ok());
  CO_CHECK_EQ(counted_events(observatory), std::uint64_t{2});
}

CO_TEST(contract_a_short_trace_counter_line_is_refused) {
  Observatory observatory(cotest::test_options());
  auto host = cotest::start_host(observatory, "pub.trace", Provenance::ImportedTrace);
  const Result<TraceImportReport> report = import_trace_text(
      std::string(kTraceMagic) +
          "\ncounter ctr.trace REMOTE_READ DELTA GLOBAL 64 1 10 64 IMPORTED_TRACE 100\n",
      *host, host.get(), true);
  CO_CHECK(!report.ok());
}

CO_TEST(contract_a_trace_cannot_vouch_for_hardware) {
  Observatory observatory(cotest::test_options());
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory, "pub.trace", Provenance::ImportedTrace);
  const Result<TraceImportReport> report = import_trace_text(
      std::string(kTraceMagic) +
          "\nevent REMOTE_READ region.test.0 1 ACCELERATOR:acc.a MEMORY_DOMAIN:md.host.a READ "
          "SHARED SHARED 64 1 EXACT_EVENT REGION - HARDWARE_PERFORMANCE_COUNTER 1000\n",
      *host, host.get(), true);
  CO_REQUIRE(report.ok());
  const SnapshotPtr snapshot = observatory.snapshot();
  CO_REQUIRE(!snapshot->aggregates().empty());
  for (const auto& entry : snapshot->aggregates().buckets()) {
    CO_CHECK(entry.second.reality() == Reality::Mixed);
  }
}

}  // namespace
