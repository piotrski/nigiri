#include "gtest/gtest.h"

#include <optional>
#include <string>
#include <vector>

#include "nigiri/loader/load.h"
#include "nigiri/rt/create_rt_timetable.h"
#include "nigiri/rt/frun.h"
#include "nigiri/rt/gtfsrt_resolve_run.h"
#include "nigiri/rt/gtfsrt_update.h"
#include "nigiri/rt/rt_timetable.h"
#include "nigiri/timetable.h"

#include "../raptor_search.h"
#include "./util.h"

using namespace date;
using namespace nigiri;
using namespace nigiri::loader;
using namespace nigiri::loader::gtfs;
using namespace std::chrono_literals;
using namespace std::string_view_literals;

namespace {

// Three trips of one vehicle block (tram turning at terminals A and B).
// They are merged into a single transport; adjacent trips share the
// terminal stop index:
//
//   stop_idx  0    1    2    3    4    5    6
//   stop      A    C    B    D    A    C    B
//   T1        dep  .    arr
//   T2                  dep  .    arr
//   T3                            dep  .    arr
//
// Realtime updates mimic ZTP Kraków: trip_id + stop_id + absolute times,
// without stop_sequence, start_time or start_date.
constexpr auto const kTimetable = R"(
# agency.txt
agency_id,agency_name,agency_url,agency_timezone
ZTP,ZTP,https://example.org,Europe/Warsaw

# stops.txt
stop_id,stop_name,stop_lat,stop_lon
A,A,50.00,20.00
B,B,50.10,20.10
C,C,50.05,20.05
D,D,50.08,20.02

# routes.txt
route_id,agency_id,route_short_name,route_type
R,ZTP,70,0

# trips.txt
route_id,service_id,trip_id,block_id
R,S,T1,X
R,S,T2,X
R,S,T3,X

# stop_times.txt
trip_id,arrival_time,departure_time,stop_id,stop_sequence
T1,21:10:00,21:10:00,A,1
T1,21:20:00,21:20:00,C,2
T1,21:30:00,21:30:00,B,3
T2,21:39:00,21:39:00,B,1
T2,21:45:00,21:45:00,D,2
T2,21:50:00,21:50:00,A,3
T3,22:00:00,22:00:00,A,1
T3,22:10:00,22:10:00,C,2
T3,22:20:00,22:20:00,B,3

# calendar_dates.txt
service_id,date,exception_type
S,20261031,1
)"sv;

constexpr auto const kDay = date::sys_days{2026_y / October / 31};

// Europe/Warsaw is UTC+1 on 2026-10-31 (after the DST switch).
unixtime_t local(std::chrono::minutes const t) {
  return std::chrono::time_point_cast<unixtime_t::duration>(kDay + t - 1h);
}

struct stop_update {
  std::string stop_id_;
  std::optional<std::chrono::minutes> arr_{};
  std::optional<std::chrono::minutes> dep_{};
  bool skipped_{false};
};

struct trip_update {
  std::string trip_id_;
  std::vector<stop_update> stops_{};
  bool cancelled_{false};
  std::string vehicle_{};
};

transit_realtime::FeedMessage to_msg(std::vector<trip_update> const& updates) {
  auto msg = transit_realtime::FeedMessage{};
  auto const hdr = msg.mutable_header();
  hdr->set_gtfs_realtime_version("2.0");
  hdr->set_incrementality(
      transit_realtime::FeedHeader_Incrementality_FULL_DATASET);
  hdr->set_timestamp(test::to_unix(local(21h)));

  for (auto const& u : updates) {
    auto const e = msg.add_entity();
    e->set_id(u.trip_id_);
    auto const tu = e->mutable_trip_update();
    tu->mutable_trip()->set_trip_id(u.trip_id_);
    if (!u.vehicle_.empty()) {
      tu->mutable_vehicle()->set_id(u.vehicle_);
    }
    if (u.cancelled_) {
      tu->mutable_trip()->set_schedule_relationship(
          transit_realtime::TripDescriptor_ScheduleRelationship_CANCELED);
    }
    for (auto const& s : u.stops_) {
      auto const stu = tu->add_stop_time_update();
      stu->set_stop_id(s.stop_id_);
      if (s.skipped_) {
        stu->set_schedule_relationship(
            transit_realtime::
                TripUpdate_StopTimeUpdate_ScheduleRelationship_SKIPPED);
      }
      if (s.arr_.has_value()) {
        stu->mutable_arrival()->set_time(
            static_cast<std::int64_t>(test::to_unix(local(*s.arr_))));
      }
      if (s.dep_.has_value()) {
        stu->mutable_departure()->set_time(
            static_cast<std::int64_t>(test::to_unix(local(*s.dep_))));
      }
    }
  }
  return msg;
}

timetable load_block_timetable() {
  return loader::load(mem_dir::read(kTimetable),
                      {date::sys_days{2026_y / October / 25},
                       date::sys_days{2026_y / November / 5}});
}

rt::run resolve(timetable const& tt,
                rt_timetable const& rtt,
                std::string const& trip_id) {
  auto td = transit_realtime::TripDescriptor{};
  td.set_trip_id(trip_id);
  return rt::gtfsrt_resolve_run(kDay, tt, &rtt, source_idx_t{0}, td).first;
}

// Whole block transport (all three trips).
rt::frun block(timetable const& tt, rt_timetable const& rtt) {
  auto const r = resolve(tt, rtt, "T1");
  EXPECT_TRUE(r.valid());
  return rt::frun::from_t(tt, &rtt, r.t_);
}

std::uint64_t apply(timetable const& tt,
                    rt_timetable& rtt,
                    std::vector<trip_update> const& updates) {
  return rt::gtfsrt_update_msg(tt, rtt, source_idx_t{0}, "ZTP", to_msg(updates))
      .total_entities_success_;
}

// The run of one trip, with the realtime transport of its vehicle.
rt::frun trip(timetable const& tt,
              rt_timetable const& rtt,
              std::string const& trip_id) {
  return rt::frun{tt, &rtt, resolve(tt, rtt, trip_id)};
}

// T1 arrives at B (21:30) 25 min late on V1, a stand-in V2 runs T2 on time
// (21:39) from there: Kraków line 139 on 2026-12-22.
trip_update const kLate{.trip_id_ = "T1",
                        .stops_ = {{.stop_id_ = "B", .arr_ = 21h + 55min}},
                        .vehicle_ = "V1"};
trip_update const kStandIn{
    .trip_id_ = "T2",
    .stops_ = {{.stop_id_ = "B", .dep_ = 21h + 40min},
               {.stop_id_ = "D", .arr_ = 21h + 46min, .dep_ = 21h + 47min},
               {.stop_id_ = "A", .arr_ = 21h + 52min}},
    .vehicle_ = "V2"};

constexpr auto const kArr = event_type::kArr;
constexpr auto const kDep = event_type::kDep;

}  // namespace

TEST(rt, block_terminal_layout) {
  auto const tt = load_block_timetable();
  auto const rtt = rt::create_rt_timetable(tt, kDay);

  auto const r1 = resolve(tt, rtt, "T1");
  auto const r2 = resolve(tt, rtt, "T2");
  auto const r3 = resolve(tt, rtt, "T3");
  ASSERT_TRUE(r1.valid());
  ASSERT_TRUE(r2.valid());
  ASSERT_TRUE(r3.valid());
  ASSERT_EQ(r1.t_, r2.t_);
  ASSERT_EQ(r2.t_, r3.t_);
  EXPECT_EQ((interval{stop_idx_t{0U}, stop_idx_t{3U}}), r1.stop_range_);
  EXPECT_EQ((interval{stop_idx_t{2U}, stop_idx_t{5U}}), r2.stop_range_);
  EXPECT_EQ((interval{stop_idx_t{4U}, stop_idx_t{7U}}), r3.stop_range_);
  EXPECT_EQ(7U, block(tt, rtt).size());
}

// (a) An early arrival of the incoming trip at the shared terminal must not
// move the next trip's departure (Kraków line 70 at Pleszów, 2026-10-31:
// arrival 21:30 predicted 21:25 made the 21:39 departure show 21:34).
TEST(rt, block_terminal_incoming_only_keeps_next_departure) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  EXPECT_EQ(
      1U,
      apply(tt, rtt,
            {{.trip_id_ = "T1",
              .stops_ = {
                  {.stop_id_ = "C", .arr_ = 21h + 15min, .dep_ = 21h + 15min},
                  {.stop_id_ = "B", .arr_ = 21h + 25min}}}}));

  auto const fr = block(tt, rtt);
  EXPECT_EQ(local(21h + 15min), fr[1].time(kDep));
  EXPECT_EQ(local(21h + 25min), fr[2].time(kArr));
  EXPECT_EQ(local(21h + 39min), fr[2].time(kDep));
  EXPECT_EQ(local(21h + 45min), fr[3].time(kArr));
  EXPECT_EQ(local(21h + 50min), fr[4].time(kArr));
  EXPECT_EQ(local(22h), fr[4].time(kDep));
}

// (a) Same with a relative (delay) update.
TEST(rt, block_terminal_incoming_only_delay_keeps_next_departure) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  auto const stats = rt::gtfsrt_update_msg(
      tt, rtt, source_idx_t{0}, "ZTP",
      test::to_feed_msg({test::trip{.trip_id_ = "T1",
                                    .delays_ = {{.stop_id_ = "B",
                                                 .ev_type_ = kArr,
                                                 .delay_minutes_ = -5}}}},
                        kDay + 20h));
  EXPECT_EQ(1U, stats.total_entities_success_);

  auto const fr = block(tt, rtt);
  EXPECT_EQ(local(21h + 25min), fr[2].time(kArr));
  EXPECT_EQ(local(21h + 39min), fr[2].time(kDep));
  EXPECT_EQ(local(21h + 45min), fr[3].time(kArr));
}

// (b) An explicit departure prediction of the outgoing trip wins over the
// incoming trip's arrival, independent of the entity order in the feed.
TEST(rt, block_terminal_explicit_outgoing_departure_wins_in_any_order) {
  auto const tt = load_block_timetable();
  auto const incoming = trip_update{
      .trip_id_ = "T1", .stops_ = {{.stop_id_ = "B", .arr_ = 21h + 25min}}};
  auto const outgoing = trip_update{
      .trip_id_ = "T2", .stops_ = {{.stop_id_ = "B", .dep_ = 21h + 42min}}};

  for (auto const& updates :
       {std::vector{incoming, outgoing}, std::vector{outgoing, incoming}}) {
    SCOPED_TRACE(updates.front().trip_id_ + " first");
    auto rtt = rt::create_rt_timetable(tt, kDay);
    EXPECT_EQ(2U, apply(tt, rtt, updates));

    auto const fr = block(tt, rtt);
    EXPECT_EQ(local(21h + 25min), fr[2].time(kArr));
    EXPECT_EQ(local(21h + 42min), fr[2].time(kDep));
    // T2's own +3 min still propagates along T2 ...
    EXPECT_EQ(local(21h + 48min), fr[3].time(kArr));
    EXPECT_EQ(local(21h + 53min), fr[4].time(kArr));
    // ... and is absorbed by the layover before T3.
    EXPECT_EQ(local(22h), fr[4].time(kDep));
  }
}

// A late incoming arrival that still fits into the layover does not delay
// the next departure (previously the full +6 min were copied onto it).
TEST(rt, block_terminal_late_arrival_within_layover) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  EXPECT_EQ(1U, apply(tt, rtt,
                      {{.trip_id_ = "T1",
                        .stops_ = {{.stop_id_ = "B", .arr_ = 21h + 36min}}}}));

  auto const fr = block(tt, rtt);
  EXPECT_EQ(local(21h + 36min), fr[2].time(kArr));
  EXPECT_EQ(local(21h + 39min), fr[2].time(kDep));
  EXPECT_EQ(local(21h + 45min), fr[3].time(kArr));
}

// A late incoming arrival after the next trip's scheduled departure holds
// that departure: the vehicle never leaves before it has arrived. Like
// upstream nigiri (#419), the delay itself is not propagated into the next
// trip; its later stops are only kept monotonic.
TEST(rt, block_terminal_late_arrival_after_next_departure) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  EXPECT_EQ(1U, apply(tt, rtt,
                      {{.trip_id_ = "T1",
                        .stops_ = {{.stop_id_ = "B", .arr_ = 21h + 47min}}}}));

  auto const fr = block(tt, rtt);
  EXPECT_EQ(local(21h + 47min), fr[2].time(kArr));
  EXPECT_EQ(local(21h + 47min), fr[2].time(kDep));
  EXPECT_EQ(local(21h + 47min), fr[3].time(kArr));
  EXPECT_EQ(local(21h + 47min), fr[3].time(kDep));
  EXPECT_EQ(local(21h + 50min), fr[4].time(kArr));
  EXPECT_EQ(local(22h), fr[4].time(kDep));
}

// The departure hold is independent of the entity order, also when the
// outgoing trip has an (earlier, contradicting) prediction. Downstream, the
// outgoing trip keeps its own +3 min; the hold only keeps times monotonic.
TEST(rt, block_terminal_late_arrival_holds_explicit_departure_in_any_order) {
  auto const tt = load_block_timetable();
  auto const incoming = trip_update{
      .trip_id_ = "T1", .stops_ = {{.stop_id_ = "B", .arr_ = 21h + 47min}}};
  auto const outgoing = trip_update{
      .trip_id_ = "T2", .stops_ = {{.stop_id_ = "B", .dep_ = 21h + 42min}}};

  for (auto const& updates :
       {std::vector{incoming, outgoing}, std::vector{outgoing, incoming}}) {
    SCOPED_TRACE(updates.front().trip_id_ + " first");
    auto rtt = rt::create_rt_timetable(tt, kDay);
    EXPECT_EQ(2U, apply(tt, rtt, updates));

    auto const fr = block(tt, rtt);
    EXPECT_EQ(local(21h + 47min), fr[2].time(kArr));
    EXPECT_EQ(local(21h + 47min), fr[2].time(kDep));
    EXPECT_EQ(local(21h + 48min), fr[3].time(kArr));
    EXPECT_EQ(local(21h + 48min), fr[3].time(kDep));
    EXPECT_EQ(local(21h + 53min), fr[4].time(kArr));
    EXPECT_EQ(local(22h), fr[4].time(kDep));
  }
}

// Same with a relative (delay) prediction for the outgoing departure.
TEST(rt, block_terminal_late_arrival_holds_delayed_departure_in_any_order) {
  auto const tt = load_block_timetable();
  auto const incoming = trip_update{
      .trip_id_ = "T1", .stops_ = {{.stop_id_ = "B", .arr_ = 21h + 47min}}};
  auto const outgoing =
      test::to_feed_msg({test::trip{.trip_id_ = "T2",
                                    .delays_ = {{.stop_id_ = "B",
                                                 .ev_type_ = kDep,
                                                 .delay_minutes_ = 3}}}},
                        kDay + 20h);

  for (auto const incoming_first : {true, false}) {
    SCOPED_TRACE(incoming_first ? "T1 first" : "T2 first");
    auto rtt = rt::create_rt_timetable(tt, kDay);
    if (incoming_first) {
      EXPECT_EQ(1U, apply(tt, rtt, {incoming}));
    }
    EXPECT_EQ(1U,
              rt::gtfsrt_update_msg(tt, rtt, source_idx_t{0}, "ZTP", outgoing)
                  .total_entities_success_);
    if (!incoming_first) {
      EXPECT_EQ(1U, apply(tt, rtt, {incoming}));
    }

    auto const fr = block(tt, rtt);
    EXPECT_EQ(local(21h + 47min), fr[2].time(kArr));
    EXPECT_EQ(local(21h + 47min), fr[2].time(kDep));
    EXPECT_EQ(local(21h + 48min), fr[3].time(kArr));
    EXPECT_EQ(local(21h + 53min), fr[4].time(kArr));
    EXPECT_EQ(local(22h), fr[4].time(kDep));
  }
}

// A later update of the outgoing trip that starts after its first stop
// keeps the earlier departure prediction instead of resetting it to the
// schedule (upstream nigiri #419 starts without a propagated delay).
TEST(rt, block_terminal_later_update_keeps_departure_prediction) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  EXPECT_EQ(1U, apply(tt, rtt,
                      {{.trip_id_ = "T2",
                        .stops_ = {{.stop_id_ = "B", .dep_ = 21h + 42min}}}}));
  EXPECT_EQ(1U, apply(tt, rtt,
                      {{.trip_id_ = "T2",
                        .stops_ = {{.stop_id_ = "D", .arr_ = 21h + 49min}}}}));

  auto const fr = block(tt, rtt);
  EXPECT_EQ(local(21h + 30min), fr[2].time(kArr));
  EXPECT_EQ(local(21h + 42min), fr[2].time(kDep));
  EXPECT_EQ(local(21h + 49min), fr[3].time(kArr));
  EXPECT_EQ(local(21h + 49min), fr[3].time(kDep));
  EXPECT_EQ(local(21h + 54min), fr[4].time(kArr));
  EXPECT_EQ(local(22h), fr[4].time(kDep));
}

// (c) Inside a trip, an arrival without departure still propagates to that
// stop's departure and onwards until the end of the trip.
TEST(rt, block_terminal_propagation_within_trip) {
  auto const tt = load_block_timetable();
  auto const t1 = trip_update{
      .trip_id_ = "T1", .stops_ = {{.stop_id_ = "C", .arr_ = 21h + 23min}}};
  auto const t2 = trip_update{
      .trip_id_ = "T2", .stops_ = {{.stop_id_ = "D", .arr_ = 21h + 48min}}};

  for (auto const& updates : {std::vector{t1, t2}, std::vector{t2, t1}}) {
    SCOPED_TRACE(updates.front().trip_id_ + " first");
    auto rtt = rt::create_rt_timetable(tt, kDay);
    EXPECT_EQ(2U, apply(tt, rtt, updates));

    auto const fr = block(tt, rtt);
    // T1: +3 min at C propagates to C departure and B arrival.
    EXPECT_EQ(local(21h + 23min), fr[1].time(kArr));
    EXPECT_EQ(local(21h + 23min), fr[1].time(kDep));
    EXPECT_EQ(local(21h + 33min), fr[2].time(kArr));
    // Not onto T2's departure (absorbed by the layover).
    EXPECT_EQ(local(21h + 39min), fr[2].time(kDep));
    // T2: +3 min at D propagates to D departure and A arrival.
    EXPECT_EQ(local(21h + 48min), fr[3].time(kArr));
    EXPECT_EQ(local(21h + 48min), fr[3].time(kDep));
    EXPECT_EQ(local(21h + 53min), fr[4].time(kArr));
    // Not onto T3's departure.
    EXPECT_EQ(local(22h), fr[4].time(kDep));
  }
}

// (d) The last stop of the whole transport has no departure; arrival updates
// and propagation onto it are unchanged.
TEST(rt, block_terminal_last_stop_of_transport) {
  auto const tt = load_block_timetable();

  {
    auto rtt = rt::create_rt_timetable(tt, kDay);
    EXPECT_EQ(1U,
              apply(tt, rtt,
                    {{.trip_id_ = "T3",
                      .stops_ = {{.stop_id_ = "C", .dep_ = 22h + 15min}}}}));
    auto const fr = block(tt, rtt);
    EXPECT_EQ(local(22h + 15min), fr[5].time(kDep));
    EXPECT_EQ(local(22h + 25min), fr[6].time(kArr));
  }

  {
    auto rtt = rt::create_rt_timetable(tt, kDay);
    EXPECT_EQ(1U,
              apply(tt, rtt,
                    {{.trip_id_ = "T3",
                      .stops_ = {{.stop_id_ = "B", .arr_ = 22h + 17min}}}}));
    auto const fr = block(tt, rtt);
    EXPECT_EQ(local(22h + 10min), fr[5].time(kDep));
    EXPECT_EQ(local(22h + 17min), fr[6].time(kArr));
  }
}

// (e) A skipped shared terminal keeps the existing stop cancellation (the
// stop entry is shared, so it is closed for both trips). Only the departure
// time is no longer taken over from the incoming trip.
TEST(rt, block_terminal_skipped_shared_stop) {
  auto const tt = load_block_timetable();

  {
    auto rtt = rt::create_rt_timetable(tt, kDay);
    EXPECT_EQ(1U, apply(tt, rtt,
                        {{.trip_id_ = "T1",
                          .stops_ = {{.stop_id_ = "C", .arr_ = 21h + 23min},
                                     {.stop_id_ = "B", .skipped_ = true}}}}));
    auto const fr = block(tt, rtt);
    EXPECT_FALSE(fr.is_cancelled());
    EXPECT_TRUE(fr[2].is_cancelled());
    EXPECT_FALSE(fr[2].in_allowed());
    EXPECT_FALSE(fr[2].out_allowed());
    EXPECT_EQ(local(21h + 33min), fr[2].time(kArr));
    EXPECT_EQ(local(21h + 39min), fr[2].time(kDep));
    EXPECT_FALSE(fr[3].is_cancelled());
    EXPECT_EQ(local(21h + 45min), fr[3].time(kArr));
  }

  {
    auto rtt = rt::create_rt_timetable(tt, kDay);
    EXPECT_EQ(1U,
              apply(tt, rtt,
                    {{.trip_id_ = "T2",
                      .stops_ = {{.stop_id_ = "B", .skipped_ = true},
                                 {.stop_id_ = "D", .arr_ = 21h + 48min}}}}));
    auto const fr = block(tt, rtt);
    EXPECT_TRUE(fr[2].is_cancelled());
    EXPECT_EQ(local(21h + 30min), fr[2].time(kArr));
    EXPECT_EQ(local(21h + 39min), fr[2].time(kDep));
    EXPECT_EQ(local(21h + 48min), fr[3].time(kArr));
    EXPECT_FALSE(fr[1].is_cancelled());
  }
}

// (e) Cancelling a trip of the block keeps the existing behaviour: the
// shared transport is cancelled for the day; no times are changed.
TEST(rt, block_terminal_cancelled_incoming_trip) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  EXPECT_EQ(1U, apply(tt, rtt, {{.trip_id_ = "T1", .cancelled_ = true}}));

  auto const fr = block(tt, rtt);
  EXPECT_TRUE(fr.is_cancelled());
  EXPECT_EQ(local(21h + 30min), fr[2].time(kArr));
  EXPECT_EQ(local(21h + 39min), fr[2].time(kDep));
}

// (f) Another vehicle runs the next trip: it does not wait for the late one,
// and the late one is not pulled forward, whatever the order in the feed.
TEST(rt, block_vehicles_stand_in_does_not_wait) {
  auto const tt = load_block_timetable();
  for (auto const& updates :
       {std::vector{kLate, kStandIn}, std::vector{kStandIn, kLate}}) {
    SCOPED_TRACE(updates.front().trip_id_ + " first");
    auto rtt = rt::create_rt_timetable(tt, kDay);
    EXPECT_EQ(2U, apply(tt, rtt, updates));

    auto const t1 = trip(tt, rtt, "T1");
    auto const t2 = trip(tt, rtt, "T2");
    auto const t3 = trip(tt, rtt, "T3");
    EXPECT_EQ(t1.t_, t2.t_);
    EXPECT_NE(t1.rt_, t2.rt_);
    EXPECT_EQ(local(21h + 55min), t1[2].time(kArr));
    EXPECT_EQ(local(21h + 40min), t2[0].time(kDep));
    EXPECT_EQ(local(21h + 46min), t2[1].time(kArr));
    EXPECT_EQ(local(21h + 47min), t2[1].time(kDep));
    EXPECT_EQ(local(21h + 52min), t2[2].time(kArr));

    // T3 has no reported vehicle: it stays with the one before it.
    EXPECT_EQ(t2.rt_, t3.rt_);
    EXPECT_EQ(local(22h), t3[0].time(kDep));

    // Stops, trips and scheduled times are still the static transport's.
    EXPECT_EQ("B", t2[0].id());
    EXPECT_EQ(local(21h + 39min), t2[0].scheduled_time(kDep));
    EXPECT_FALSE(t1.is_cancelled());
    EXPECT_FALSE(t2.is_cancelled());
  }
}

TEST(rt, block_vehicles_segments) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);
  EXPECT_EQ(2U, apply(tt, rtt, {kLate, kStandIn}));

  auto const a = trip(tt, rtt, "T1").rt_;
  auto const b = trip(tt, rtt, "T2").rt_;
  EXPECT_EQ((interval{stop_idx_t{0U}, stop_idx_t{3U}}), rtt.active_stops(a));
  EXPECT_EQ((interval{stop_idx_t{2U}, stop_idx_t{7U}}), rtt.active_stops(b));
  // At the shared terminal, V1 arrives and V2 departs.
  EXPECT_TRUE(rtt.is_active(a, 2U, kArr));
  EXPECT_FALSE(rtt.is_active(a, 2U, kDep));
  EXPECT_FALSE(rtt.is_active(b, 2U, kArr));
  EXPECT_TRUE(rtt.is_active(b, 2U, kDep));
  for (auto i = stop_idx_t{0U}; i != 7U; ++i) {
    EXPECT_EQ(i > 2U,
              stop{rtt.rt_transport_location_seq_[a][i]}.is_cancelled());
    EXPECT_EQ(i < 2U,
              stop{rtt.rt_transport_location_seq_[b][i]}.is_cancelled());
  }
}

// The same vehicle (or an unknown one) cannot leave before it has arrived.
TEST(rt, block_vehicles_same_vehicle_still_waits) {
  auto const tt = load_block_timetable();
  for (auto const vehicle : {"V1", ""}) {
    SCOPED_TRACE(vehicle);
    auto rtt = rt::create_rt_timetable(tt, kDay);
    auto next = kStandIn;
    next.vehicle_ = vehicle;
    EXPECT_EQ(2U, apply(tt, rtt, {kLate, next}));

    auto const t2 = trip(tt, rtt, "T2");
    EXPECT_EQ(trip(tt, rtt, "T1").rt_, t2.rt_);
    EXPECT_EQ(local(21h + 55min), t2[0].time(kDep));
    EXPECT_EQ(local(21h + 55min), t2[2].time(kArr));
    EXPECT_EQ(1U, rtt.n_rt_transports());
  }
}

// V1 comes back for T3 after V2 ran T2.
TEST(rt, block_vehicles_three_segments) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);
  auto stand_in = kStandIn;
  stand_in.stops_.back().arr_ = 22h + 9min;
  EXPECT_EQ(3U, apply(tt, rtt,
                      {{.trip_id_ = "T3",
                        .stops_ = {{.stop_id_ = "A", .dep_ = 22h + 1min}},
                        .vehicle_ = "V1"},
                       stand_in,
                       kLate}));

  EXPECT_EQ(3U, rtt.n_rt_transports());
  EXPECT_EQ(local(21h + 55min), trip(tt, rtt, "T1")[2].time(kArr));
  EXPECT_EQ(local(21h + 40min), trip(tt, rtt, "T2")[0].time(kDep));
  EXPECT_EQ(local(22h + 9min), trip(tt, rtt, "T2")[2].time(kArr));
  EXPECT_EQ(local(22h + 1min), trip(tt, rtt, "T3")[0].time(kDep));
  EXPECT_EQ(local(22h + 11min), trip(tt, rtt, "T3")[1].time(kArr));
}

// The next message of an incremental timetable finds the block split.
TEST(rt, block_vehicles_repeated_update) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);
  EXPECT_EQ(2U, apply(tt, rtt, {kLate, kStandIn}));
  auto const n = rtt.n_rt_transports();
  auto later = kStandIn;
  later.stops_.back().arr_ = 21h + 53min;
  EXPECT_EQ(2U, apply(tt, rtt, {later, kLate}));

  EXPECT_EQ(n, rtt.n_rt_transports());
  EXPECT_EQ(local(21h + 55min), trip(tt, rtt, "T1")[2].time(kArr));
  EXPECT_EQ(local(21h + 53min), trip(tt, rtt, "T2")[2].time(kArr));
}

// A split after the hold was applied: the stand-in's own times replace it.
TEST(rt, block_vehicles_split_after_update_without_vehicles) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);
  auto late = kLate;
  late.vehicle_.clear();
  EXPECT_EQ(1U, apply(tt, rtt, {late}));
  EXPECT_EQ(local(21h + 55min), trip(tt, rtt, "T2")[0].time(kDep));
  EXPECT_EQ(2U, apply(tt, rtt, {kLate, kStandIn}));
  EXPECT_EQ(local(21h + 40min), trip(tt, rtt, "T2")[0].time(kDep));
  EXPECT_EQ(local(21h + 46min), trip(tt, rtt, "T2")[1].time(kArr));
}

// Cancelling one vehicle's trip leaves the other vehicle's trips running.
TEST(rt, block_vehicles_cancelled_trip) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);
  EXPECT_EQ(2U, apply(tt, rtt, {kLate, kStandIn}));
  EXPECT_EQ(1U, apply(tt, rtt, {{.trip_id_ = "T1", .cancelled_ = true}}));
  EXPECT_TRUE(trip(tt, rtt, "T1").is_cancelled());
  EXPECT_FALSE(trip(tt, rtt, "T2").is_cancelled());
}

TEST(rt, block_vehicles_stand_in_arrival_only_at_first_stop) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);
  EXPECT_EQ(2U, apply(tt, rtt,
                      {kLate,
                       {.trip_id_ = "T2",
                        .stops_ = {{.stop_id_ = "B", .arr_ = 21h + 42min}},
                        .vehicle_ = "V2"}}));

  EXPECT_EQ(local(21h + 42min), trip(tt, rtt, "T2")[0].time(kDep));
}

TEST(rt, block_vehicles_routing) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);
  EXPECT_EQ(2U, apply(tt, rtt, {kLate, kStandIn}));
  rtt.update_lbs(tt);

  // B -> D: the stand-in at 21:40, not held until 21:55.
  auto const direct =
      test::raptor_search(tt, &rtt, "B", "D", local(21h + 35min));
  ASSERT_EQ(1U, direct.size());
  EXPECT_EQ(local(21h + 46min), direct.begin()->arrival_time());

  // C -> D: V1 brings the rider to B at 21:55, after V2 has left with T2.
  // Riding through is only possible on one vehicle.
  EXPECT_EQ(0U,
            test::raptor_search(tt, &rtt, "C", "D", local(21h + 15min)).size());

  auto same = rt::create_rt_timetable(tt, kDay);
  auto next = kStandIn;
  next.vehicle_ = "V1";
  EXPECT_EQ(2U, apply(tt, same, {kLate, next}));
  same.update_lbs(tt);
  EXPECT_EQ(
      1U, test::raptor_search(tt, &same, "C", "D", local(21h + 15min)).size());
}

// (f) The feed only lists the stops ahead. The scheduled time of a passed stop
// is not a prediction: it must not hold an early vehicle (Kraków line 164 on
// 2026-12-23, due 18:59 and shown at 19:10).
TEST(rt, early_vehicle_is_not_held_by_passed_stops) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  // Left C (scheduled 22:10) and is 12 min early.
  EXPECT_EQ(1U, apply(tt, rtt,
                      {{.trip_id_ = "T3",
                        .stops_ = {{.stop_id_ = "B", .arr_ = 22h + 8min}}}}));

  auto const fr = block(tt, rtt);
  EXPECT_EQ(local(22h + 8min), fr[6].time(kArr));
  EXPECT_EQ(rt_data_state::kPredicted, fr[6].data_state(kArr));
  // The passed stops give way instead.
  EXPECT_EQ(local(22h + 8min), fr[5].time(kDep));
  EXPECT_EQ(local(22h + 8min), fr[5].time(kArr));
  EXPECT_EQ(rt_data_state::kNoRtData, fr[5].data_state(kDep));
  EXPECT_EQ(local(22h), fr[4].time(kDep));
}

TEST(rt, early_vehicle_keeps_every_upcoming_stop) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  EXPECT_EQ(
      1U,
      apply(tt, rtt,
            {{.trip_id_ = "T2",
              .stops_ = {
                  {.stop_id_ = "D", .arr_ = 21h + 35min, .dep_ = 21h + 36min},
                  {.stop_id_ = "A", .arr_ = 21h + 41min}}}}));

  auto const fr = block(tt, rtt);
  EXPECT_EQ(local(21h + 30min), fr[2].time(kArr));
  EXPECT_EQ(local(21h + 35min), fr[2].time(kDep));
  EXPECT_EQ(local(21h + 35min), fr[3].time(kArr));
  EXPECT_EQ(local(21h + 36min), fr[3].time(kDep));
  EXPECT_EQ(local(21h + 41min), fr[4].time(kArr));
  EXPECT_EQ(local(22h), fr[4].time(kDep));
}

TEST(rt, early_vehicle_with_relative_delay) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  auto msg = to_msg({{.trip_id_ = "T2", .stops_ = {{.stop_id_ = "D"}}}});
  msg.mutable_entity(0)
      ->mutable_trip_update()
      ->mutable_stop_time_update(0)
      ->mutable_arrival()
      ->set_delay(-600);
  rt::gtfsrt_update_msg(tt, rtt, source_idx_t{0}, "ZTP", msg);

  auto const fr = block(tt, rtt);
  EXPECT_EQ(local(21h + 35min), fr[3].time(kArr));
  EXPECT_EQ(local(21h + 35min), fr[3].time(kDep));
  EXPECT_EQ(local(21h + 40min), fr[4].time(kArr));
}

// A previous trip of the block the feed no longer lists does not hold the next
// trip either. One it reports still does (block_terminal_late_*).
TEST(rt, early_vehicle_is_not_held_by_unreported_previous_trip) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  EXPECT_EQ(
      1U,
      apply(tt, rtt,
            {{.trip_id_ = "T2",
              .stops_ = {
                  {.stop_id_ = "B", .dep_ = 21h + 25min},
                  {.stop_id_ = "D", .arr_ = 21h + 31min, .dep_ = 21h + 31min},
                  {.stop_id_ = "A", .arr_ = 21h + 36min}}}}));

  auto const fr = block(tt, rtt);
  EXPECT_EQ(local(21h + 20min), fr[1].time(kDep));
  EXPECT_EQ(local(21h + 25min), fr[2].time(kArr));
  EXPECT_EQ(local(21h + 25min), fr[2].time(kDep));
  EXPECT_EQ(local(21h + 31min), fr[3].time(kArr));
  EXPECT_EQ(local(21h + 36min), fr[4].time(kArr));
}

// Passed stops moved for an early prediction return to schedule when a later
// update in the same timetable no longer needs that.
TEST(rt, early_vehicle_passed_stops_follow_later_update) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);
  auto const at_b = [](std::chrono::minutes const t) {
    return std::vector<trip_update>{
        {.trip_id_ = "T3", .stops_ = {{.stop_id_ = "B", .arr_ = t}}}};
  };

  apply(tt, rtt, at_b(22h + 5min));
  EXPECT_EQ(local(22h + 5min), block(tt, rtt)[5].time(kDep));
  apply(tt, rtt, at_b(22h + 3min));
  EXPECT_EQ(local(22h + 3min), block(tt, rtt)[5].time(kDep));
  EXPECT_EQ(local(22h + 3min), block(tt, rtt)[6].time(kArr));
  apply(tt, rtt, at_b(22h + 25min));
  EXPECT_EQ(local(22h + 10min), block(tt, rtt)[5].time(kDep));
  EXPECT_EQ(local(22h + 25min), block(tt, rtt)[6].time(kArr));
}

// A stop the feed lists without data is still ahead: the vehicle does not leave
// it before its schedule.
TEST(rt, early_prediction_does_not_move_stop_with_no_data) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);

  auto msg = to_msg(
      {{.trip_id_ = "T3",
        .stops_ = {{.stop_id_ = "C"}, {.stop_id_ = "B", .arr_ = 22h + 8min}}}});
  msg.mutable_entity(0)
      ->mutable_trip_update()
      ->mutable_stop_time_update(0)
      ->set_schedule_relationship(
          transit_realtime::
              TripUpdate_StopTimeUpdate_ScheduleRelationship_NO_DATA);
  rt::gtfsrt_update_msg(tt, rtt, source_idx_t{0}, "ZTP", msg);

  auto const fr = block(tt, rtt);
  EXPECT_EQ(local(22h + 10min), fr[5].time(kDep));
  EXPECT_EQ(rt_data_state::kNoRtData, fr[5].data_state(kDep));
  EXPECT_EQ(local(22h + 10min), fr[6].time(kArr));
}

// The same at the terminal two trips of a block share, whichever trip is
// updated first.
TEST(rt, early_departure_does_not_move_no_data_terminal_arrival) {
  auto const tt = load_block_timetable();
  auto const t1 = trip_update{.trip_id_ = "T1", .stops_ = {{.stop_id_ = "B"}}};
  auto const t2 = trip_update{
      .trip_id_ = "T2", .stops_ = {{.stop_id_ = "B", .dep_ = 21h + 25min}}};
  for (auto const t1_first : {true, false}) {
    auto rtt = rt::create_rt_timetable(tt, kDay);
    auto msg = t1_first ? to_msg({t1, t2}) : to_msg({t2, t1});
    msg.mutable_entity(t1_first ? 0 : 1)
        ->mutable_trip_update()
        ->mutable_stop_time_update(0)
        ->set_schedule_relationship(
            transit_realtime::
                TripUpdate_StopTimeUpdate_ScheduleRelationship_NO_DATA);
    rt::gtfsrt_update_msg(tt, rtt, source_idx_t{0}, "ZTP", msg);

    auto const fr = block(tt, rtt);
    EXPECT_EQ(local(21h + 30min), fr[2].time(kArr)) << t1_first;
    EXPECT_EQ(local(21h + 30min), fr[2].time(kDep)) << t1_first;

    // Once the feed no longer lists the arrival, it was passed.
    auto const passed =
        trip_update{.trip_id_ = "T1", .stops_ = {{.stop_id_ = "unknown"}}};
    for (auto const passed_first : {true, false}) {
      auto next = rtt;
      apply(tt, next, passed_first ? std::vector{passed, t2}
                                   : std::vector{t2, passed});
      auto const terminal = block(tt, next)[2];
      EXPECT_EQ(local(21h + 25min), terminal.time(kDep))
          << t1_first << passed_first;
      EXPECT_EQ(rt_data_state::kPredicted, terminal.data_state(kDep))
          << t1_first << passed_first;
    }
  }
}

// T1's arrival holds T2's first stops, but T2's own delay reaches the stops it
// does not list, whichever update comes first.
TEST(rt, held_arrival_propagates_its_own_delay_in_any_order) {
  auto const tt = load_block_timetable();
  auto const t1 = trip_update{
      .trip_id_ = "T1", .stops_ = {{.stop_id_ = "B", .arr_ = 21h + 40min}}};
  auto const t2 = trip_update{
      .trip_id_ = "T2",
      .stops_ = {{.stop_id_ = "B", .dep_ = 21h + 38min},
                 {.stop_id_ = "D", .arr_ = 21h + 39min}}};
  for (auto const& updates : {std::vector{t1, t2}, std::vector{t2, t1}}) {
    auto rtt = rt::create_rt_timetable(tt, kDay);
    apply(tt, rtt, updates);
    auto const fr = block(tt, rtt);
    EXPECT_EQ(local(21h + 40min), fr[3].time(kArr));
    EXPECT_EQ(local(21h + 44min), fr[4].time(kArr));
  }
}

// The terminal's arrival belongs to the previous trip of the block.
TEST(rt, early_vehicle_reports_moved_terminal_arrival) {
  auto const tt = load_block_timetable();
  auto rtt = rt::create_rt_timetable(tt, kDay);
  auto arrival_delay = std::optional<duration_t>{};
  rtt.set_change_callback(
      [&](transport, stop_idx_t const stop, event_type const ev,
          std::optional<location_idx_t>, std::optional<bool>,
          std::optional<duration_t> const delay) {
        if (stop == 2U && ev == kArr) {
          arrival_delay = delay;
        }
      });
  apply(
      tt, rtt,
      {{.trip_id_ = "T2", .stops_ = {{.stop_id_ = "B", .dep_ = 21h + 25min}}}});

  EXPECT_EQ(local(21h + 25min), block(tt, rtt)[2].time(kArr));
  EXPECT_EQ(std::optional{duration_t{-5}}, arrival_delay);
}
