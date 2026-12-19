#include "cachepilot/gateway/cachepilot_router.hpp"
#include <array>
#include <iostream>
#include <thread>
#include <latch>
#include <limits>
using namespace cachepilot;
using namespace std::chrono_literals;

int main(int argc,char** argv) {
    using prefix::CacheTier;
    const auto now = registry::Clock::now();
    registry::NodeRegistry reg(100ms);
    prefix::PrefixCacheIndex index(1);
    metrics::MetricsCollector m;
    scheduler::SchedulingEngine s;
    gateway::CachePilotRouter router(reg,index,m,s);
    std::array<std::int32_t,2> t{1,2};
    const scheduler::SchedulingRequest req{"r","m",2,t,180};
    reg.register_node({"a","m","old"},now);
    reg.register_node({"b","m","other"},now);
    if (argc > 1) {
        std::latch begin(2);
        std::string_view which(argv[1]);
        if (which=="index") {
            std::jthread reader([&] {
                begin.arrive_and_wait();
                for(int i=0;i<256;++i) (void)index.query("m",t);
            });
            begin.arrive_and_wait();
            for(int i=0;i<256;++i) index.insert("m","a",CacheTier::Device,t);
        } else if (which=="router") {
            std::jthread reader([&] {
                begin.arrive_and_wait();
                for(int i=0;i<40;++i) router.handle_request(req,[](auto&,auto&){return gateway::DispatchResult{true,5,{}};},now);
            });
            begin.arrive_and_wait();
            for(int i=0;i<400;++i) router.set_cache_index_available(i%2);
        }
        return 0;
    }
    const auto first = std::span(t).first(1);
    index.insert("m","a",CacheTier::Device,t);
    index.insert("m","a",CacheTier::CpuLocal,first);
    index.evict("m","a",CacheTier::Device,first);
    std::cout<<"mixed tier CPU prefix (expected 2): "<<index.query("m",t).front().hits.cpu_local_tokens<<"\n";
    m.update_node_load("a",12,.2,now);
    m.record_ttft("a",5,now+10s);
    std::cout<<"load stale after TTFT-only update (expected 1): "<<m.is_stale("a",5s,now+10s)<<"\n";
    s.set_strategy(scheduler::SchedulingStrategy::RoundRobin);
    auto h=reg.get_healthy_candidates("m",now);
    s.select(req,h,index,m,now);
    h.resize(1);
    std::cout<<"RR after removing b (expected a): "<<s.select(req,h,index,m,now).selected_instance_id<<"\n";
    reg.heartbeat("a",now+50ms);
    reg.heartbeat("a",now);
    std::cout<<"heartbeat regressed (expected 0): "<<(reg.get_node("a")->last_heartbeat==now)<<"\n";
    m.remove_instance("a");
    s.set_strategy(scheduler::SchedulingStrategy::CacheSloAdaptive);
    bool replaced=false;
    const auto later=now+80ms;
    auto out=router.handle_request(req,[&](auto& n,auto&){
        if(n.instance_id=="a"){
            replaced=reg.register_node({"a","m","new"},later);
            reg.unregister_node("b");
            reg.register_node({"c","m","spare"},later);
            return gateway::DispatchResult{false,0,"failed"};
        }
        return gateway::DispatchResult{true,1,{}};
    },later);
    if(!replaced || reg.get_node("a")->endpoint!="new")return 3;
    std::cout<<"retry after removal (expected c): "<<out.final_instance_id<<"\n";
    std::cout<<"replacement healthy (expected 1): "<<(reg.get_node("a")->status==registry::NodeStatus::Healthy)<<"\n";
    return 0;
}
