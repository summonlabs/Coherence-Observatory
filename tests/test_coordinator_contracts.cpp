// Coherence Observatory 1.0.0
// Copyright 2026 Summon Software Labs.
// Apache License 2.0 -- see LICENSE.
//
// Contracts of the coordinator and its remote clients, over real loopback
// sockets.
#include "test_framework.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "coherence/client.hpp"
#include "coherence/coordinator.hpp"
#include "coherence/protocol.hpp"
#include "detail/platform.hpp"
#include "detail/transport.hpp"
#include "detail/wire.hpp"

namespace {

using namespace sol::coherence;

CoordinatorOptions loopback(const std::string& state_path = std::string()) {
  CoordinatorOptions options;
  options.bind_host = "127.0.0.1";
  options.state_path = state_path;
  options.save_on_shutdown = false;
  options.observatory = cotest::test_options();
  return options;
}

ClientOptions dial(std::uint16_t port) {
  ClientOptions options;
  options.host = "127.0.0.1";
  options.port = port;
  options.client_name = "contract";
  // A slow machine is not a failure: wait as long as it takes.
  options.connect_timeout_ms = 0;
  options.receive_timeout_ms = 0;
  return options;
}

PublisherRegistration identity(const std::string& id, std::uint64_t boot) {
  PublisherRegistration registration;
  registration.id = PublisherId{id};
  registration.boot = PublisherBootId{boot};
  registration.provenance = Provenance::SyntheticBackend;
  return registration;
}

std::string scratch_state(const char* name) {
  const std::filesystem::path path =
      cotest::work_directory() / (std::string("cohobs-coordinator-") + name);
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return path.string();
}

/// Waits until the coordinator has noticed that every connection ended.
void wait_until_idle(const CoordinatorServer& server) {
  while (server.connection_count() != 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

std::uint64_t accepted_events(CoordinatorServer& server, const char* id) {
  const Result<PublisherView> view = server.observatory().publisher(PublisherId{id});
  return view.ok() ? view.value().accepted_events : 0;
}

// ---- Publishing --------------------------------------------------------

CO_TEST(coordinator_remote_publisher_numbers_its_evidence) {
  CoordinatorServer server(loopback());
  CO_REQUIRE(server.start().ok());
  cotest::register_test_topology(server.observatory());
  ObservationPublisher publisher;
  CO_REQUIRE(publisher.connect(dial(server.port()), identity("pub.auto", 1)).ok());
  for (int i = 0; i < 5; ++i) {
    const IngestionOutcome outcome =
        publisher.publish(cotest::exact_observation(0, EventType::RemoteRead, 100 + i)).value();
    CO_CHECK(outcome.disposition == IngestionDisposition::Accepted);
    CO_CHECK(outcome.counted);
  }
  const EventSequence reserved = publisher.next_sequence();
  CO_CHECK(publisher.next_sequence() > reserved);
  CO_CHECK_EQ(accepted_events(server, "pub.auto"), std::uint64_t{5});
}

CO_TEST(coordinator_reports_late_and_uncounted_evidence) {
  CoordinatorServer server(loopback());
  CO_REQUIRE(server.start().ok());
  cotest::register_test_topology(server.observatory());
  ObservationPublisher publisher;
  CO_REQUIRE(publisher.connect(dial(server.port()), identity("pub.late", 1)).ok());
  auto publish = [&publisher](std::uint64_t sequence, std::uint64_t region_generation) {
    Observation observation = cotest::exact_observation(0, EventType::RemoteRead, 100);
    observation.sequence = EventSequence{sequence};
    observation.region_generation = MemoryRegionGeneration{region_generation};
    return publisher.publish(observation).value();
  };
  CO_CHECK(publish(1, 1).disposition == IngestionDisposition::Accepted);
  CO_CHECK(publish(3, 1).disposition == IngestionDisposition::Accepted);
  CO_CHECK(publish(2, 1).disposition == IngestionDisposition::AcceptedLate);
  const IngestionOutcome stale = publish(4, 9);
  CO_CHECK(stale.disposition == IngestionDisposition::Accepted);
  CO_CHECK(!stale.counted);

  std::vector<Observation> batch;
  for (const std::uint64_t sequence : {std::uint64_t{7}, std::uint64_t{6}}) {
    batch.push_back(cotest::exact_observation(0, EventType::RemoteRead, 200));
    batch.back().sequence = EventSequence{sequence};
  }
  const Result<BatchOutcome> outcome = publisher.publish_batch(batch);
  CO_REQUIRE(outcome.ok());
  CO_CHECK_EQ(outcome.value().accepted, std::uint64_t{1});
  CO_CHECK_EQ(outcome.value().accepted_late, std::uint64_t{1});
}

CO_TEST(coordinator_returns_the_outcome_of_a_counter_sample) {
  CoordinatorServer server(loopback());
  CO_REQUIRE(server.start().ok());
  cotest::register_test_topology(server.observatory());
  ObservationPublisher publisher;
  CO_REQUIRE(publisher.connect(dial(server.port()), identity("pub.counter", 1)).ok());
  CounterPublication sample;
  sample.counter = CounterId{"ctr.remote"};
  sample.mapped_type = EventType::RemoteRead;
  sample.scope = CounterScope::PerDevice;
  sample.generation = CounterGeneration{1};
  sample.provenance = Provenance::SyntheticBackend;
  sample.granularity = EvidenceGranularity::Device;
  sample.source = cotest::ref_accelerator("acc.a");
  sample.raw_value = 100;
  CO_CHECK(publisher.publish_counter(sample).value().accepted);
  sample.raw_value = 140;
  const CounterOutcome grown = publisher.publish_counter(sample).value();
  CO_CHECK(grown.accepted && grown.produced_delta);
  CO_CHECK_EQ(grown.delta, std::uint64_t{40});
  sample.raw_value = 3;
  CO_CHECK(publisher.publish_counter(sample).value().discontinuity);
}

CO_TEST(coordinator_connection_publishes_only_its_own_evidence) {
  CoordinatorServer server(loopback());
  CO_REQUIRE(server.start().ok());
  cotest::register_test_topology(server.observatory());
  CO_REQUIRE(server.observatory().register_publisher(identity("pub.victim", 77)).ok());
  ObservationPublisher publisher;
  CO_REQUIRE(publisher.connect(dial(server.port()), identity("pub.other", 1)).ok());
  Observation forged = cotest::exact_observation(0, EventType::RemoteRead, 100);
  forged.source_publisher = PublisherId{"pub.victim"};
  forged.publisher_boot = PublisherBootId{77};
  CO_CHECK(publisher.publish(forged).value().disposition == IngestionDisposition::Rejected);
  CO_CHECK_EQ(accepted_events(server, "pub.victim"), std::uint64_t{0});
}

CO_TEST(coordinator_refuses_a_batch_above_the_frame_bound_before_sending_it) {
  CoordinatorServer server(loopback());
  CO_REQUIRE(server.start().ok());
  cotest::register_test_topology(server.observatory());
  ObservationPublisher publisher;
  CO_REQUIRE(publisher.connect(dial(server.port()), identity("pub.large", 1)).ok());
  Observation heavy = cotest::exact_observation(0, EventType::RemoteRead, 100);
  for (std::size_t i = 0; i < Limits::kMaxMetadataEntries; ++i) {
    heavy.metadata.add("key." + std::to_string(i),
                       std::string(Limits::kMaxMetadataValueLength, 'v'));
  }
  const Result<BatchOutcome> refused =
      publisher.publish_batch(std::vector<Observation>(Limits::kMaxBatchEvents, heavy));
  CO_CHECK(refused.code() == ErrorCode::TooLarge);
  CO_CHECK(publisher.connected());
  const IngestionOutcome next = publisher.publish(heavy).value();
  CO_CHECK(next.disposition == IngestionDisposition::Accepted);
  CO_CHECK_EQ(next.missing_sequences, std::uint64_t{0});
}

// ---- Publisher authority -----------------------------------------------

CO_TEST(coordinator_boot_is_held_by_one_connection) {
  CoordinatorServer server(loopback());
  CO_REQUIRE(server.start().ok());
  cotest::register_test_topology(server.observatory());
  ObservationPublisher holder;
  CO_REQUIRE(holder.connect(dial(server.port()), identity("pub.held", 5)).ok());
  {
    ObservationPublisher second;
    CO_CHECK(second.connect(dial(server.port()), identity("pub.held", 5)).code() ==
             ErrorCode::StaleBoot);
  }
  while (server.connection_count() != 1) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CO_CHECK(holder.publish(cotest::exact_observation(0, EventType::RemoteRead, 100))
               .value()
               .disposition == IngestionDisposition::Accepted);
}

CO_TEST(coordinator_shutdown_is_not_a_publisher_failure) {
  CoordinatorOptions options = loopback(scratch_state("shutdown.bin"));
  options.save_on_shutdown = true;
  CoordinatorServer first(options);
  CO_REQUIRE(first.start().ok());
  ObservationPublisher lost;
  CO_REQUIRE(lost.connect(dial(first.port()), identity("pub.lost", 3)).ok());
  lost.close();
  wait_until_idle(first);
  ObservationPublisher live;
  CO_REQUIRE(live.connect(dial(first.port()), identity("pub.live", 4)).ok());
  CO_REQUIRE(first.stop().ok());

  CoordinatorServer second(options);
  CO_REQUIRE(second.start().ok());
  ObservationPublisher resumed;
  CO_CHECK(resumed.connect(dial(second.port()), identity("pub.live", 4)).ok());
  ObservationPublisher dead;
  CO_CHECK(dead.connect(dial(second.port()), identity("pub.lost", 3)).code() ==
           ErrorCode::StaleBoot);
  CO_CHECK(second.stop().ok());
  std::error_code ignored;
  std::filesystem::remove(options.state_path, ignored);
}

CO_TEST(coordinator_grants_the_configured_grace_period) {
  CoordinatorOptions options = loopback();
  options.publisher_reap_delay_ns = 3600ll * 1000000000ll;
  CoordinatorServer server(options);
  CO_REQUIRE(server.start().ok());
  ObservationPublisher first;
  CO_REQUIRE(first.connect(dial(server.port()), identity("pub.grace", 5)).ok());
  first.close();
  wait_until_idle(server);
  CO_CHECK(server.observatory().publisher(PublisherId{"pub.grace"}).value().current);
  ObservationPublisher again;
  CO_CHECK(again.connect(dial(server.port()), identity("pub.grace", 5)).ok());
  again.close();
  wait_until_idle(server);
  CO_CHECK(server.stop().ok());
  CO_CHECK(server.observatory().publisher(PublisherId{"pub.grace"}).value().fenced);
}

CO_TEST(coordinator_tells_a_client_above_the_bound_why_it_is_refused) {
  CoordinatorOptions options = loopback();
  options.max_connections = 1;
  CoordinatorServer server(options);
  CO_REQUIRE(server.start().ok());
  ObservationClient first;
  CO_REQUIRE(first.connect(dial(server.port())).ok());
  {
    ObservationClient second;
    CO_CHECK(second.connect(dial(server.port())).code() == ErrorCode::Capacity);
  }
  CO_CHECK_EQ(server.connection_count(), std::size_t{1});
  CO_CHECK(first.query_snapshot().ok());
  first.close();
  wait_until_idle(server);
  ObservationClient third;
  CO_CHECK(third.connect(dial(server.port())).ok());
}

// ---- Start and epochs --------------------------------------------------

CO_TEST(coordinator_epoch_is_durable_before_it_is_used) {
  const CoordinatorOptions options = loopback(scratch_state("epoch.bin"));
  std::uint64_t previous = 0;
  for (int start = 0; start < 3; ++start) {
    // Nothing is saved on the way out, as after a crash.
    CoordinatorServer server(options);
    CO_REQUIRE(server.start().ok());
    const std::uint64_t epoch = server.observatory().coordinator_epoch().value();
    CO_CHECK(epoch > previous);
    previous = epoch;
    CO_CHECK(server.stop().ok());
  }
  std::error_code ignored;
  std::filesystem::remove(options.state_path, ignored);
}

CO_TEST(coordinator_that_cannot_listen_changes_no_state) {
  CoordinatorServer first(loopback());
  CO_REQUIRE(first.start().ok());
  CoordinatorOptions options = loopback(scratch_state("port.bin"));
  {
    Observatory source(cotest::test_options());
    CO_REQUIRE(source.save_state(options.state_path).ok());
  }
  options.port = first.port();
  CoordinatorServer second(options);
  CO_CHECK(!second.start().ok());
  CO_CHECK_EQ(second.observatory().coordinator_epoch().value(), std::uint64_t{1});
  std::error_code ignored;
  std::filesystem::remove(options.state_path, ignored);
}

// ---- Administration ----------------------------------------------------

CO_TEST(coordinator_answers_with_the_new_topology_generation) {
  CoordinatorServer server(loopback());
  CO_REQUIRE(server.start().ok());
  ObservatoryAdminClient admin;
  CO_REQUIRE(admin.connect(dial(server.port())).ok());
  CO_REQUIRE(admin.bump_topology("first").ok());
  const Result<TopologyGeneration> generation = admin.bump_topology("second");
  CO_REQUIRE(generation.ok());
  CO_CHECK(generation.value() == server.observatory().topology_generation());
}

CO_TEST(coordinator_trailing_bytes_register_nothing) {
  CoordinatorServer server(loopback());
  CO_REQUIRE(server.start().ok());
  Result<detail::Socket> connected = detail::tcp_connect("127.0.0.1", server.port(), 0);
  CO_REQUIRE(connected.ok());
  const detail::Socket socket = connected.take();
  std::vector<std::uint8_t> buffer;
  Frame hello;
  hello.type = MessageType::Hello;
  PayloadWriter greeting;
  greeting.u16(kWireProtocolVersion);
  greeting.u8(static_cast<std::uint8_t>(ClientRole::Admin));
  greeting.text("admin", Limits::kMaxNameLength);
  hello.payload = greeting.data();
  CO_REQUIRE(detail::send_frame(socket, hello).ok());
  CO_REQUIRE(detail::receive_frame(socket, buffer).ok());

  NodeRecord node;
  node.id = NodeId{"node.trailing"};
  PayloadWriter writer;
  writer.u8(static_cast<std::uint8_t>(ResourceKind::Node));
  CO_REQUIRE(detail::write_node(writer, node).ok());
  writer.u8(std::uint8_t{1});
  Frame frame;
  frame.type = MessageType::RegisterResource;
  frame.payload = writer.data();
  CO_REQUIRE(detail::send_frame(socket, frame).ok());
  const Result<Frame> answer = detail::receive_frame(socket, buffer);
  CO_REQUIRE(answer.ok());
  CO_CHECK(answer.value().type == MessageType::Error);
  CO_CHECK_EQ(server.observatory().snapshot()->nodes().size(), std::size_t{1});
}

// ---- Queries -----------------------------------------------------------

CO_TEST(coordinator_long_identities_fit_every_answer) {
  CoordinatorServer server(loopback());
  CO_REQUIRE(server.start().ok());
  Observatory& observatory = server.observatory();
  cotest::register_test_topology(observatory);
  const std::string device = "acc." + std::string(58, 'a');
  const std::string domain = "md." + std::string(58, 'm');
  AcceleratorRecord accelerator;
  accelerator.id = AcceleratorId{device};
  accelerator.generation = DeviceGeneration{1};
  CO_REQUIRE(observatory.register_accelerator(accelerator).ok());
  MemoryDomainRecord memory;
  memory.id = MemoryDomainId{domain};
  memory.generation = MemoryDomainGeneration{1};
  CO_REQUIRE(observatory.register_memory_domain(memory).ok());
  auto host = cotest::start_host(observatory);
  for (int i = 0; i < 24; ++i) {
    Observation observation = cotest::exact_observation(0, EventType::RemoteRead, 100 + i);
    observation.source = cotest::ref_accelerator(device.c_str());
    observation.target = cotest::ref_domain(domain.c_str());
    host->publish(std::move(observation));
    Observation write =
        cotest::exact_observation(2, EventType::WriteExclusiveTransition, 200 + i);
    write.source = cotest::ref_accelerator(i % 2 == 0 ? "acc.a" : "acc.b");
    write.direction = AccessDirection::Write;
    write.granularity = EvidenceGranularity::CacheLine;
    write.metadata.add("line.index", std::string(Limits::kMaxMetadataValueLength, '7'));
    host->publish(std::move(write));
    Observation invalidation = cotest::exact_observation(2, EventType::Invalidation, 300 + i);
    invalidation.granularity = EvidenceGranularity::CacheLine;
    host->publish(std::move(invalidation));
  }
  ObservationClient client;
  CO_REQUIRE(client.connect(dial(server.port())).ok());
  const Result<SnapshotPtr> snapshot = client.query_snapshot();
  CO_REQUIRE(snapshot.ok());
  CO_CHECK(snapshot.value()->aggregates().find(AggregateKey{
               AggregateDimension::SourceTargetPair, device + "->" + domain}) != nullptr);
  CO_CHECK(client.query_findings().ok());
}

CO_TEST(coordinator_an_oversized_answer_is_an_error_not_a_broken_stream) {
  CoordinatorServer server(loopback());
  CO_REQUIRE(server.start().ok());
  Observatory& observatory = server.observatory();
  cotest::register_test_topology(observatory);
  auto host = cotest::start_host(observatory);
  // Every counter that restarted is one finding of several hundred bytes.
  for (int counter = 0; counter < 3500; ++counter) {
    CounterPublication sample;
    sample.counter = CounterId{"ctr." + std::to_string(counter)};
    sample.mapped_type = EventType::RemoteRead;
    sample.scope = CounterScope::PerDevice;
    sample.generation = CounterGeneration{1};
    sample.provenance = Provenance::SyntheticBackend;
    sample.granularity = EvidenceGranularity::Device;
    sample.source = cotest::ref_accelerator("acc.a");
    sample.raw_value = 9;
    CO_REQUIRE(host->publish_counter(sample).ok());
    sample.raw_value = 1;
    CO_REQUIRE(host->publish_counter(sample).ok());
  }
  ObservationClient client;
  CO_REQUIRE(client.connect(dial(server.port())).ok());
  CO_CHECK(client.query_findings().code() == ErrorCode::Internal);
  CO_CHECK(client.query_attribution(MemoryRegionId{"region.test.0"}).ok());
}

CO_TEST(coordinator_a_late_answer_is_never_read_as_the_next_one) {
  Result<detail::Socket> listening = detail::tcp_listen("127.0.0.1", 0, 1);
  CO_REQUIRE(listening.ok());
  const detail::Socket listener = listening.take();
  std::atomic<bool> first_call_returned{false};
  // Answers the handshake, then answers the first request only after the
  // client has given up on it.
  std::thread peer([&listener, &first_call_returned]() {
    Result<detail::Socket> accepted = detail::tcp_accept(listener);
    if (!accepted.ok()) {
      return;
    }
    const detail::Socket socket = accepted.take();
    std::vector<std::uint8_t> buffer;
    if (!detail::receive_frame(socket, buffer).ok()) {
      return;
    }
    PayloadWriter greeting;
    greeting.u16(kWireProtocolVersion);
    greeting.u64(1);
    greeting.u64(1);
    greeting.u64(1);
    greeting.text("slow", Limits::kMaxNameLength);
    greeting.text("127.0.0.1:0", Limits::kMaxRegionAnnotationLength);
    greeting.u8(static_cast<std::uint8_t>(ClientRole::Admin));
    Frame hello;
    hello.type = MessageType::HelloAck;
    hello.payload = greeting.data();
    detail::send_frame(socket, hello);
    detail::receive_frame(socket, buffer);
    while (!first_call_returned.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    PayloadWriter writer;
    detail::write_ack(writer, detail::AckPayload{});
    Frame ack;
    ack.type = MessageType::Ack;
    ack.payload = writer.data();
    detail::send_frame(socket, ack);
    detail::receive_frame(socket, buffer);
  });
  ClientOptions options = dial(detail::socket_local_port(listener).value());
  options.receive_timeout_ms = 200;
  {
    ObservatoryAdminClient admin;
    const bool connected = admin.connect(options).ok();
    CO_CHECK(connected);
    CO_CHECK(!admin.fence_publisher(PublisherId{"pub.a"}, FenceReason::Administrative, "x").ok());
    first_call_returned.store(true);
    CO_CHECK(!admin.retire_region(MemoryRegionId{"region.a"}, MemoryRegionGeneration{1}, "y").ok());
    CO_CHECK(!admin.connected());
  }
  peer.join();
}

}  // namespace
