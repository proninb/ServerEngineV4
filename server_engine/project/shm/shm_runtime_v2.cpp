#include "release_link_eligibility.hpp"
#include "../graph/construction_semantics.hpp"
#include "../persistence/byte_patch.hpp"
#include "shm_runtime_v2.hpp"

#include "../abi/abi_layout.hpp"
#include "../construction/execution_lanes.hpp"
#include "../persistence/compiled_project.hpp"
#include "../persistence/runtime_project.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <type_traits>
#include <utility>

#include "runtime_plan_profile.hpp"
#include "link_plan_batch.hpp"
#include "link_parallel_batch.hpp"
namespace cw::server {
namespace rpp01 = runtime_plan_profile01;

class shm_runtime_v2_link_builder final {
public:
    shm_runtime_v2_link_builder(
        const compiled_project_view& project,
        const server_abi_configuration& abi,
        const shm_layout& layout,
        shm_runtime_v2& output,
        shm_runtime_v2_physical_plan_telemetry*
            telemetry = nullptr,
        bool stage_publish_links = false) noexcept
        : project(project),
          abi(abi),
          layout(layout),
          output(output),
          telemetry(telemetry),
          stage_publish_links(stage_publish_links) {
    }

    [[nodiscard]] shm_runtime_v2_result build() {

        if (telemetry != nullptr) {
            *telemetry = {};
        }

        reset_execution();

        const auto compatible =
            validate_target();

        if (compatible !=
            shm_runtime_v2_result::success) {

            return compatible;
        }

        const auto links =
            build_links_phase();

        if (links !=
            shm_runtime_v2_result::success) {

            return links;
        }

        const auto initializations =
            build_initializations_phase();

        if (initializations !=
            shm_runtime_v2_result::success) {

            return initializations;
        }

        if (telemetry != nullptr) {
            telemetry->total_dereferences =
                static_cast<std::uint64_t>(
                    output.endpoint_dereferences.size());

            telemetry->
                initialization_dereferences =
                telemetry->total_dereferences >=
                        telemetry->link_dereferences
                    ? telemetry->total_dereferences -
                        telemetry->link_dereferences
                    : 0;

            telemetry->parallel_lanes = 1;
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    build_links_only() {

        reset_execution();

        const auto compatible =
            validate_target();

        if (compatible !=
            shm_runtime_v2_result::success) {

            return compatible;
        }

        return build_links_phase();
    }

    [[nodiscard]] shm_runtime_v2_result
    build_initializations_only() {

        reset_execution();

        const auto compatible =
            validate_target();

        if (compatible !=
            shm_runtime_v2_result::success) {

            return compatible;
        }

        const auto result =
            build_initializations_phase();

        if (result ==
                shm_runtime_v2_result::success &&
            telemetry != nullptr) {

            telemetry->
                initialization_dereferences =
                static_cast<std::uint64_t>(
                    output.endpoint_dereferences.size());
        }

        return result;
    }

    [[nodiscard]] static
    shm_runtime_v2_result merge_parallel(
        shm_runtime_v2&& links,
        shm_runtime_v2&& initializations,
        shm_runtime_v2& output,
        shm_runtime_v2_physical_plan_telemetry*
            telemetry) {

        output.compact_link_offsets = links.compact_link_offsets && initializations.compact_link_offsets;
        const auto link_dereferences =
            links.endpoint_dereferences.size();

        const auto initialization_dereferences =
            initializations.
                endpoint_dereferences.size();

        if (link_dereferences >
                static_cast<std::size_t>(
                    (std::numeric_limits<
                        std::uint32_t>::max)()) ||
            initialization_dereferences >
                static_cast<std::size_t>(
                    (std::numeric_limits<
                        std::uint32_t>::max)()) -
                    link_dereferences) {

            return shm_runtime_v2_result::
                overflow;
        }

        const auto rebase =
            static_cast<std::uint32_t>(
                link_dereferences);

        if (rebase != 0) {
            for (auto& initialization :
                 initializations.initializations) {

                if (initialization.target.
                        dereference_count == 0) {

                    continue;
                }

                if (initialization.target.
                        dereference_begin >
                    (std::numeric_limits<
                        std::uint32_t>::max)() -
                        rebase) {

                    return shm_runtime_v2_result::
                        overflow;
                }

                initialization.target.
                    dereference_begin +=
                        rebase;
            }
        }

        output.links =
            std::move(
                links.links);
        output.staged_physical_links = links.staged_physical_links;
        output.staged_links = std::move(links.staged_links);
        output.staged_packed_links = links.staged_packed_links;
        output.packed_links = std::move(links.packed_links);
        output.staged_programs = std::move(links.staged_programs);

        output.initializations =
            std::move(
                initializations.
                    initializations);
        output.initialization_bytes = std::move(initializations.initialization_bytes);

        output.live_link_count_value =
            links.live_link_count_value;

        output.link_dereference_count_value =
            link_dereferences;

        if (link_dereferences == 0) {
            output.endpoint_dereferences =
                std::move(
                    initializations.
                        endpoint_dereferences);
        }
        else if (initialization_dereferences == 0) {
            output.endpoint_dereferences =
                std::move(
                    links.endpoint_dereferences);
        }
        else {
            output.endpoint_dereferences =
                std::move(
                    links.endpoint_dereferences);

            output.endpoint_dereferences.reserve(
                link_dereferences +
                initialization_dereferences);

            output.endpoint_dereferences.insert(
                output.endpoint_dereferences.end(),
                initializations.
                    endpoint_dereferences.begin(),
                initializations.
                    endpoint_dereferences.end());
        }

        if (telemetry != nullptr) {
            telemetry->link_dereferences =
                static_cast<std::uint64_t>(
                    link_dereferences);

            telemetry->
                initialization_dereferences =
                static_cast<std::uint64_t>(
                    initialization_dereferences);

            telemetry->total_dereferences =
                static_cast<std::uint64_t>(
                    output.endpoint_dereferences.size());

            telemetry->parallel_lanes = 2;
        }

        return shm_runtime_v2_result::
            success;
    }

private:
    // Bounded per-preparation caches contain only immutable Project/ABI results.
    // Recipes retain WHERE-independent tails; each caller gets its own root and
    // dereference span so persistence sizing and link order stay unchanged.
    struct root_cache_entry { identity_ref id{}; object_entry value{}; shm_offset offset = 0; };
    struct recipe_cache_entry {
        type_ref root_type{};
        endpoint_ref member{};
        type_ref value_type{};
        bool pointer_target = false;
        shm_runtime_v2::endpoint_program program{};
    };
    std::array<root_cache_entry, 16> root_cache{};
    std::array<recipe_cache_entry, 1024> recipe_cache{};
    std::span<recipe_cache_entry> link_recipes;
    std::span<root_cache_entry> batch_root_view;
    std::span<recipe_cache_entry> batch_path_view;
    runtime_link_batch01::census* batch_stats = nullptr;
    std::span<const root_cache_entry> parallel_roots;
    std::span<shm_runtime_v2_compact_link> parallel_packed;
    std::size_t parallel_begin = 0;

    [[nodiscard]] bool stage_endpoint(
        const shm_runtime_v2::endpoint_program& input,
        shm_offset& direct, std::uint32_t& slot) {
        direct = 0;
        slot = 0;
        if (input.dereference_count == 0) {
            if (input.root >= layout.size() || input.tail > layout.size() - input.root)
                return false;
            const auto position = input.root + input.tail;
            if (position >= layout.size()) return false;
            direct = position;
            return true;
        }
        if (input.dereference_begin > output.endpoint_dereferences.size() ||
            input.dereference_count > output.endpoint_dereferences.size() - input.dereference_begin ||
            output.staged_programs.size() >= UINT32_MAX)
            return false;
        output.staged_programs.push_back({input.root, input.tail,
            input.dereference_begin, input.dereference_count});
        slot = static_cast<std::uint32_t>(output.staged_programs.size());
        return true;
    }

    [[nodiscard]] bool stage_link(const shm_runtime_v2::link_plan& input,
                                  shm_runtime_v2_physical_link& target) {
        if (!input.target.final_reference) return false;
        target = {};
        if (!stage_endpoint(input.source, target.source, target.source_program) ||
            !stage_endpoint(input.target, target.target, target.target_program)) return false;
        target.flags = shm_runtime_v2_physical_link_live;
        if (input.source.final_reference) target.flags |= shm_runtime_v2_physical_link_source_reference;
        return true;
    }

    [[nodiscard]] static bool can_pack_stage(shm_offset size, std::size_t slots) noexcept {
        return size < shm_runtime_v2_compact_limit &&
            slots <= (shm_runtime_v2_compact_limit - 1u) / 2u;
    }

    [[nodiscard]] bool store_staged_link(const shm_runtime_v2::link_plan& input,
                                         std::size_t index) {
        if (!parallel_packed.empty()) {
            if (index < parallel_begin || index-parallel_begin >= parallel_packed.size()) return false;
            shm_runtime_v2_physical_link physical{};
            return stage_link(input,physical) &&
                pack_shm_runtime_v2_link(physical,parallel_packed[index-parallel_begin]);
        }
        if (!output.staged_packed_links)
            return stage_link(input, output.staged_links[index]);
        shm_runtime_v2_physical_link physical{};
        return stage_link(input, physical) &&
            pack_shm_runtime_v2_link(physical, output.packed_links[index]);
    }

    void reset_execution() noexcept {
        root_cache.fill({});
        recipe_cache.fill({});
        output.links.clear();
        output.staged_physical_links = false;
        output.staged_links.clear();
        output.staged_packed_links = false;
        output.packed_links.clear();
        output.staged_programs.clear();
        output.initializations.clear();
        output.initialization_bytes.clear();
        output.endpoint_dereferences.clear();
        output.live_link_count_value = 0;
        output.link_dereference_count_value = 0;
    }

    [[nodiscard]] shm_runtime_v2_result
    validate_target() const noexcept {
        output.compact_link_offsets = layout.size() < shm_runtime_v2_compact_limit;

        if (!host_compatible(
                abi.target) ||
            layout.target() !=
                abi.target) {

            return shm_runtime_v2_result::
                incompatible_abi;
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result build_link_range(
        std::size_t begin, std::size_t end, bool staged, bool dense) {
        shm_runtime_v2::link_plan scratch{};
        for (std::size_t index = begin; index < end; ++index) {
            link_record link;
            if (dense) {
                const auto handle = project.link_from_raw(static_cast<std::uint32_t>(index + 1));
                if (!project.link_raw(handle, link)) return shm_runtime_v2_result::invalid_input;
            } else {
                const auto handle = project.link_at(index);
                if (!handle) continue;
                if (handle.value() != index + 1 || !project.link(handle, link))
                    return shm_runtime_v2_result::invalid_input;
            }

            auto& plan = staged ? scratch : output.links[index];

            const auto source =
                compile_endpoint(
                    link.source,
                    plan.source);

            if (source !=
                shm_runtime_v2_result::
                    success) {

                return source;
            }

            const auto target =
                compile_endpoint(
                    link.target,
                    plan.target, nullptr, true);

            if (target !=
                    shm_runtime_v2_result::
                        success ||
                !plan.target.final_reference) {

                return target ==
                        shm_runtime_v2_result::
                            success
                    ? shm_runtime_v2_result::
                        invalid_input
                    : target;
            }

            plan.live = true;
            plan.state =
                shm_runtime_v2::
                    link_state::prepared;

            if (staged && !store_staged_link(plan, index))
                return shm_runtime_v2_result::invalid_input;
            ++output.live_link_count_value;
        }
        return shm_runtime_v2_result::success;
    }

    [[nodiscard]] shm_runtime_v2_result build_links_parallel(
        std::size_t workers, rpp01::scope& link_allocate) {
        using result = shm_runtime_v2_result;
        using clock = std::chrono::steady_clock;
        namespace parallel = runtime_link_parallel02;
        const auto total = project.link_count();
        const auto start = clock::now();
        // One immutable WHO binding table. Populate using the same checked
        // lookup as compile_endpoint; leave an invalid entry empty and allow
        // the worker's existing exact lookup to diagnose it if referenced.
        std::vector<root_cache_entry> roots(runtime_link_batch01::checked_slots(
            project.identity_count()+1, 1, sizeof(root_cache_entry)));
        for (std::size_t i = 0; i < project.object_slot_count(); ++i) {
            const auto handle = project.object_at(i);
            if (!handle) continue;
            const auto who = project.identity(handle);
            if (!who || who.kind() != identity_kind::object || who.slot() >= roots.size()) continue;
            const auto checked = project.find_object(who);
            object_entry value;
            shm_offset offset = 0;
            if (checked == handle && project.object(checked, value) && layout.object_offset(checked, offset))
                roots[who.slot()] = {who, value, offset};
        }
        const auto roots_done = clock::now();
        output.staged_physical_links = true;
        output.staged_packed_links = true;
        output.packed_links.resize(total);
        struct shard {
            shm_runtime_v2 runtime;
            result status = result::failed;
            std::size_t begin = 0, end = 0;
            std::uint64_t wall_ns = 0;
        };
        std::vector<shard> shards(workers);
        for (std::size_t i=0; i<workers; ++i) {
            const auto bounds=parallel::range(total,workers,i);
            shards[i].begin=bounds.first; shards[i].end=bounds.second;
        }
        struct job {
            shm_runtime_v2_link_builder& parent;
            std::span<const root_cache_entry> roots;
            std::span<shard> shards;
            std::size_t slots;
        } context{*this, roots, shards, parallel::recipe_slots(workers)};
        const auto run = [](void* raw, std::size_t lane) noexcept {
            auto& j = *static_cast<job*>(raw);
            if (lane >= j.shards.size()) return;
            auto& s=j.shards[lane];
            const auto began=clock::now();
            try {
                std::vector<recipe_cache_entry> recipes(j.slots);
                shm_runtime_v2_link_builder builder{j.parent.project,j.parent.abi,
                    j.parent.layout,s.runtime,nullptr,true};
                builder.link_recipes=recipes;
                builder.parallel_roots=j.roots;
                builder.parallel_begin=s.begin;
                builder.parallel_packed=std::span<shm_runtime_v2_compact_link>(j.parent.output.packed_links)
                    .subspan(s.begin,s.end-s.begin);
                s.runtime.staged_physical_links=true;
                s.runtime.staged_packed_links=true;
                s.status=builder.build_link_range(s.begin,s.end,true,true);
            } catch (...) { s.status=result::failed; }
            s.wall_ns=static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now()-began).count());
        };
        link_allocate.finish();
        rpp01::scope loop("links_loop");
        const auto loop_start=clock::now();
        execution_lanes lanes;
        if (!succeeded(lanes.start(workers)) || !succeeded(lanes.run(workers,run,&context)))
            return result::failed;
        const auto joined=clock::now();
        std::size_t program_count=0, word_count=0, live_count=0;
        for (const auto& s:shards) {
            if (s.status!=result::success) return s.status;
            if (s.runtime.live_link_count_value!=s.end-s.begin) return result::invalid_input;
            if (s.runtime.staged_programs.size()>parallel::payload_mask-program_count ||
                s.runtime.endpoint_dereferences.size()>UINT32_MAX-word_count)
                return result::overflow;
            program_count+=s.runtime.staged_programs.size();
            word_count+=s.runtime.endpoint_dereferences.size();
            live_count+=s.runtime.live_link_count_value;
        }
        if (live_count!=total) return result::invalid_input;
        output.staged_programs.reserve(program_count);
        output.endpoint_dereferences.reserve(word_count);
        // Workers already wrote packed links into their final WHERE slots.
        // Only dynamic endpoint IDs and dereference begins need rebasing.
        for (auto& s:shards) {
            const auto pp=output.staged_programs.size();
            const auto wp=output.endpoint_dereferences.size();
            const auto pc=s.runtime.staged_programs.size();
            const auto wc=s.runtime.endpoint_dereferences.size();
            if (pc && pp) {
                for (auto i=s.begin;i<s.end;++i) {
                    auto& packed=output.packed_links[i];
                    if (!parallel::rebase_word(packed.source,pc,pp) ||
                        !parallel::rebase_word(packed.target,pc,pp)) return result::overflow;
                }
            }
            for (auto& program:s.runtime.staged_programs) {
                if (!parallel::rebase_program(program,wc,wp)) return result::invalid_input;
                output.staged_programs.push_back(program);
            }
            output.endpoint_dereferences.insert(output.endpoint_dereferences.end(),
                s.runtime.endpoint_dereferences.begin(),s.runtime.endpoint_dereferences.end());
        }
        const auto merged=clock::now();
        output.live_link_count_value=live_count;
        output.link_dereference_count_value=word_count;
        const auto ns=[](auto a,auto b) noexcept {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(b-a).count());
        };
        loop.finish();
        if (telemetry) {
            telemetry->link_slots=total;
            telemetry->live_links=live_count;
            telemetry->links_ns=ns(loop_start,merged);
            telemetry->link_dereferences=word_count;
        }
        if (rpp01::enabled()) {
        using U=unsigned long long;
        std::fprintf(stderr,"CW_LINK_PARALLEL workers=%llu links=%llu roots=%llu root_entry=%llu recipe_slots=%llu recipe_entry=%llu cache_bytes=%llu programs=%llu words=%llu root_ns=%llu dispatch_ns=%llu merge_ns=%llu\n",
            U(workers),U(total),U(roots.size()),U(sizeof(root_cache_entry)),U(context.slots),U(sizeof(recipe_cache_entry)),
            U(roots.size()*sizeof(root_cache_entry)+workers*context.slots*sizeof(recipe_cache_entry)),
            U(program_count),U(word_count),U(ns(start,roots_done)),U(ns(loop_start,joined)),U(ns(joined,merged)));
        for (std::size_t i=0;i<shards.size();++i) {
            const auto& s=shards[i];
            std::fprintf(stderr,"CW_LINK_RANGE lane=%llu begin=%llu end=%llu live=%llu programs=%llu words=%llu wall_ns=%llu\n",
                U(i),U(s.begin),U(s.end),U(s.runtime.live_link_count_value),U(s.runtime.staged_programs.size()),U(s.runtime.endpoint_dereferences.size()),U(s.wall_ns));
        }
        } // runtime plan diagnostics
        return result::success;
    }

    [[nodiscard]] shm_runtime_v2_result
    build_links_phase() {
        rpp01::scope link_total("links_total");
        rpp01::scope link_allocate("links_allocate");
        if (stage_publish_links) {
            const bool w2=rpp01::flag("CW_LINK_PARALLEL_2");
            const bool w4=rpp01::flag("CW_LINK_PARALLEL_4");
            const bool w8=rpp01::flag("CW_LINK_PARALLEL_8");
            if (int(w2)+int(w4)+int(w8)>1) return shm_runtime_v2_result::invalid_input;
            const std::size_t workers=w8?8u:w4?4u:w2?2u:1u;
            if (workers>1) {
                // Eligibility failure is not a semantic or artifact failure.
                // Preserve the existing serial builder and all of its checks.
                const auto links = project.link_count();
                const auto live = project.live_link_count();
                const auto lanes = execution_lane_capacity();
                const bool packable = can_pack_stage(layout.size(),links);
                const bool census = rpp01::flag("CW_LINK_BATCH_CENSUS");
                const auto reason = release_link_eligibility01::rejection(workers,links,live,packable,census,lanes);
                if (!reason) {
                    std::fprintf(stderr,"CW_RELEASE_LINK_PATH mode=parallel workers=%llu links=%llu live=%llu lanes=%llu packable=%u census=%u reason=0\n",
                        (unsigned long long)workers,(unsigned long long)links,(unsigned long long)live,(unsigned long long)lanes,unsigned(packable),unsigned(census));
                    // A real parallel execution failure remains a failure.
                    return build_links_parallel(workers,link_allocate);
                }
                std::fprintf(stderr,"CW_RELEASE_LINK_PATH mode=serial_fallback workers=%llu links=%llu live=%llu lanes=%llu packable=%u census=%u reason=%u\n",
                    (unsigned long long)workers,(unsigned long long)links,(unsigned long long)live,(unsigned long long)lanes,unsigned(packable),unsigned(census),reason);
            }
        }

        std::vector<recipe_cache_entry> recipes;
        std::vector<root_cache_entry> indexed_roots;
        std::vector<recipe_cache_entry> indexed_paths;
        runtime_link_batch01::census census;
        const bool batch_roots = stage_publish_links && rpp01::flag("CW_LINK_BATCH_ROOTS");
        const bool batch_paths = stage_publish_links && rpp01::flag("CW_LINK_BATCH_PATHS");
        const bool batch_census = stage_publish_links && rpp01::flag("CW_LINK_BATCH_CENSUS");
        try {
            recipes.resize(262144);
            if (batch_roots)
                indexed_roots.resize(runtime_link_batch01::checked_slots(project.identity_count()+1, 1, sizeof(root_cache_entry)));
            if (batch_paths)
                indexed_paths.resize(runtime_link_batch01::checked_slots(project.endpoint_path_count(), 2, sizeof(recipe_cache_entry)));
        }
        catch (...) { return shm_runtime_v2_result::failed; }
        struct reset_link_recipes final {
            std::span<recipe_cache_entry>& view;
            std::span<root_cache_entry>& roots;
            std::span<recipe_cache_entry>& paths;
            runtime_link_batch01::census*& stats;
            ~reset_link_recipes() { view = {}; roots = {}; paths = {}; stats = nullptr; }
        } reset{link_recipes, batch_root_view, batch_path_view, batch_stats};
        link_recipes = recipes;
        batch_root_view = indexed_roots;
        batch_path_view = indexed_paths;
        batch_stats = batch_census ? &census : nullptr;
        if (stage_publish_links && rpp01::enabled())
            runtime_link_batch01::config(indexed_roots.size(), indexed_paths.size(), recipes.size(), sizeof(root_cache_entry), sizeof(recipe_cache_entry), batch_census);
        const bool staged = stage_publish_links;
        output.staged_physical_links = staged;
        output.staged_packed_links = stage_publish_links &&
            can_pack_stage(layout.size(), project.link_count());
        if (output.staged_packed_links) output.packed_links.resize(project.link_count());
        else if (staged) output.staged_links.resize(project.link_count());
        else output.links.resize(project.link_count());

        using profile_clock =
            std::chrono::steady_clock;

        if (telemetry != nullptr) {
            telemetry->link_slots =
                static_cast<std::uint64_t>(
                    project.link_count());
        }

        const auto links_started =
            telemetry != nullptr
            ? profile_clock::now()
            : profile_clock::time_point{};

        link_allocate.finish();
        rpp01::scope link_loop("links_loop");
        const auto built=build_link_range(0,project.link_count(),staged,
            project.live_link_count()==project.link_count());
        if (built!=shm_runtime_v2_result::success) return built;
        link_loop.finish();
        if (batch_stats) batch_stats->report();

        if (telemetry != nullptr) {
            telemetry->links_ns =
                static_cast<std::uint64_t>(
                    std::chrono::duration_cast<
                        std::chrono::nanoseconds>(
                        profile_clock::now() -
                        links_started)
                        .count());

            telemetry->live_links =
                static_cast<std::uint64_t>(
                    output.live_link_count_value);
        }

        if (output.live_link_count_value !=
            project.live_link_count()) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        output.link_dereference_count_value =
            output.endpoint_dereferences.size();

        if (telemetry != nullptr) {
            telemetry->link_dereferences =
                static_cast<std::uint64_t>(
                    output.
                        link_dereference_count_value);
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    build_initializations_phase() {
        rpp01::scope init_total("initializations_total");

        output.initializations.reserve(
            project.initialization_count());

        using profile_clock =
            std::chrono::steady_clock;

        const auto initializations_started =
            telemetry != nullptr
            ? profile_clock::now()
            : profile_clock::time_point{};

        for (std::size_t index = 0;
             index <
                 project.initialization_count();
             ++index) {

            object_initialization_record
                initialization;

            if (!project.initialization_at(
                    index,
                    initialization)) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            shm_runtime_v2::
                initialization_plan plan;

            type_ref target_type;

            const auto target =
                compile_endpoint(
                    initialization.target,
                    plan.target,
                    &target_type);

            if (target !=
                    shm_runtime_v2_result::
                        success ||
                plan.target.final_reference) {

                return target ==
                        shm_runtime_v2_result::
                            success
                    ? shm_runtime_v2_result::
                        invalid_input
                    : target;
            }

            if (!valid_byte_patch_target(project, initialization.target, initialization.value))
                return shm_runtime_v2_result::invalid_input;
            const auto encoded =
                encode_initialization(
                    target_type,
                    initialization.value,
                    plan);

            if (encoded !=
                shm_runtime_v2_result::
                    success) {

                return encoded;
            }

            output.initializations.push_back(
                plan);
        }

        if (telemetry != nullptr) {
            telemetry->initializations_ns =
                static_cast<std::uint64_t>(
                    std::chrono::duration_cast<
                        std::chrono::nanoseconds>(
                        profile_clock::now() -
                        initializations_started)
                        .count());

            telemetry->initializations =
                static_cast<std::uint64_t>(
                    output.initializations.size());
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] static bool host_compatible(
        abi_target target) noexcept {

#if defined(_WIN32)
        if constexpr (sizeof(void*) == 8) {
            return target ==
                abi_target::windows_x64;
        }
        else {
            return target ==
                abi_target::windows_x86;
        }
#else
        return sizeof(void*) == 8 &&
            target ==
                abi_target::posix_x64;
#endif
    }
    [[nodiscard]] bool add_offset(
        shm_offset& target,
        shm_offset value) const noexcept {

        if (value >
            (std::numeric_limits<
                shm_offset>::max)() -
                target) {

            return false;
        }

        target += value;
        return true;
    }

    void strip_cv(
        type_ref& type) const noexcept {

        derived_type_record derived;

        while (project.derived(
                   type,
                   derived) &&
               (derived.kind ==
                    derived_type_kind::
                        const_qualified ||
                derived.kind ==
                    derived_type_kind::
                        volatile_qualified)) {

            type =
                derived.child;
        }
    }

    [[nodiscard]] bool reference_referent(
        type_ref type,
        type_ref& output_type, bool pointer = false) const noexcept {

        output_type = {};

        derived_type_record derived;
        if (pointer) strip_cv(type);

        if (!project.derived(
                type,
                derived) ||
            (derived.kind !=
                 derived_type_kind::
                     lvalue_reference &&
             derived.kind !=
                 derived_type_kind::
                     rvalue_reference &&
             !(pointer && derived.kind == derived_type_kind::pointer))) {

            return false;
        }

        output_type =
            derived.child;

        return static_cast<bool>(
            output_type);
    }

    [[nodiscard]] bool record_type(
        type_ref type,
        type_handle& output_type) const noexcept {

        output_type = {};

        strip_cv(type);

        return
            type.kind() ==
                type_ref_kind::named &&
            project.named(
                type,
                output_type);
    }

    [[nodiscard]] bool value_layout(
        type_ref type,
        shm_value_layout& value) const noexcept {

        value = {};

        if (type.kind() ==
            type_ref_kind::named) {

            type_handle handle;

            return
                project.named(
                    type,
                    handle) &&
                layout.type(
                    handle,
                    value);
        }

        return layout.value(
            type,
            value);
    }

    [[nodiscard]] shm_runtime_v2_result
    append_dereference(
        shm_runtime_v2::endpoint_program& program,
        shm_offset& pending_static) {

        if (output.endpoint_dereferences.size() >=
            static_cast<std::size_t>(
                (std::numeric_limits<
                    std::uint32_t>::max)())) {

            return shm_runtime_v2_result::
                overflow;
        }

        output.endpoint_dereferences.push_back(
            pending_static);

        pending_static = 0;
        ++program.dereference_count;

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    append_member(
        type_ref& current_type,
        std::uint64_t local_value,
        shm_offset& pending_static) {

        type_handle record;

        if (!record_type(
                current_type,
                record)) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        type_entry type;

        if (!project.type(
                record,
                type) ||
            local_value >=
                type.members.count) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        const auto global =
            static_cast<std::size_t>(
                type.members.begin) +
            static_cast<std::size_t>(
                local_value);

        member_record member;
        shm_record_offset offset = 0;

        if (!project.member_at(
                global,
                member) ||
            !layout.member_offset(
                global,
                offset)) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        if (!add_offset(
                pending_static,
                static_cast<shm_offset>(
                    offset))) {

            return shm_runtime_v2_result::
                overflow;
        }

        current_type =
            member.type;

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    append_base(
        type_ref& current_type,
        std::uint64_t local_value,
        shm_offset& pending_static) {

        type_handle record;

        if (!record_type(
                current_type,
                record)) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        type_entry type;

        if (!project.type(
                record,
                type) ||
            local_value >=
                type.bases.count) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        const auto global =
            static_cast<std::size_t>(
                type.bases.begin) +
            static_cast<std::size_t>(
                local_value);

        base_record base;
        shm_record_offset offset = 0;

        if (!project.base_at(
                global,
                base) ||
            base.virtual_base() ||
            !layout.base_offset(
                global,
                offset)) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        if (!add_offset(
                pending_static,
                static_cast<shm_offset>(
                    offset))) {

            return shm_runtime_v2_result::
                overflow;
        }

        const auto base_type =
            project.find_type(
                base.type);

        if (!base_type) {
            return shm_runtime_v2_result::
                invalid_input;
        }

        current_type =
            project.named(
                base_type);

        return current_type
            ? shm_runtime_v2_result::success
            : shm_runtime_v2_result::
                invalid_input;
    }

    [[nodiscard]] shm_runtime_v2_result
    append_array(
        type_ref& current_type,
        std::uint64_t index,
        shm_offset& pending_static) {

        strip_cv(
            current_type);

        derived_type_record array;
        shm_value_layout child;

        if (!project.derived(
                current_type,
                array) ||
            array.kind !=
                derived_type_kind::
                    bounded_array ||
            index >=
                array.payload ||
            !value_layout(
                array.child,
                child) ||
            (child.size != 0 &&
             index >
                (std::numeric_limits<
                    shm_offset>::max)() /
                    child.size)) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        const auto delta =
            index *
            child.size;

        if (!add_offset(
                pending_static,
                delta)) {

            return shm_runtime_v2_result::
                overflow;
        }

        current_type =
            array.child;

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    compile_endpoint(
        object_endpoint endpoint,
        shm_runtime_v2::endpoint_program& program,
        type_ref* resolved_type = nullptr, bool pointer_target = false) {

        program = {};

        if (!endpoint.object ||
            endpoint.object.kind() !=
                identity_kind::object ||
            !endpoint.member) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        auto& root = runtime_link_batch01::root_at(batch_root_view, root_cache, endpoint.object.value(), endpoint.object.slot());
        const root_cache_entry* shared_root=nullptr;
        if (endpoint.object.slot()<parallel_roots.size()) {
            const auto& candidate=parallel_roots[endpoint.object.slot()];
            if (candidate.id==endpoint.object) shared_root=&candidate;
        }
        const bool root_hit = shared_root || root.id == endpoint.object;
        if (!root_hit) {
            const auto object = project.find_object(endpoint.object);
            object_entry value;
            shm_offset offset = 0;
            if (!object || !project.object(object, value) || !layout.object_offset(object, offset))
                return shm_runtime_v2_result::invalid_input;
            root = {endpoint.object, value, offset};
        }
        const auto& binding=shared_root ? *shared_root : root;
        const auto object_value = binding.value;
        const auto object_offset = binding.offset;
        auto& recipe = runtime_link_batch01::recipe_at(batch_path_view, link_recipes, recipe_cache,
            object_value.type.value(), endpoint.member.value(), endpoint.member.path().value(), pointer_target);
        const bool recipe_hit = recipe.root_type == object_value.type && recipe.member == endpoint.member &&
            recipe.pointer_target == pointer_target;
        if (batch_stats)
            batch_stats->observe(endpoint.object.value(), object_value.type.value(), endpoint.member.value(),
                endpoint.member.is_path(), pointer_target, root_hit, recipe_hit,
                static_cast<bool>(recipe.root_type), recipe.program.dereference_count);
        if (recipe_hit) {
            program = recipe.program;
            program.root = object_offset;
            if (program.dereference_count) {
                const auto original = program.dereference_begin;
                const auto count = program.dereference_count;
                if (output.endpoint_dereferences.size() > UINT32_MAX - count)
                    return shm_runtime_v2_result::overflow;
                program.dereference_begin = static_cast<std::uint32_t>(output.endpoint_dereferences.size());
                for (std::uint32_t i = 0; i < count; ++i) {
                    const auto delta = output.endpoint_dereferences[original + i];
                    output.endpoint_dereferences.push_back(delta);
                }
            }
            if (resolved_type) *resolved_type = recipe.value_type;
            return shm_runtime_v2_result::success;
        }

        program.root =
            object_offset;

        if (output.endpoint_dereferences.size() >
            static_cast<std::size_t>(
                (std::numeric_limits<
                    std::uint32_t>::max)())) {

            return shm_runtime_v2_result::
                overflow;
        }

        program.dereference_begin =
            static_cast<std::uint32_t>(
                output.endpoint_dereferences.size());

        type_ref current_type =
            object_value.type;

        shm_offset pending_static = 0;

        if (!endpoint.member.is_path()) {
            const auto local =
                endpoint.member.
                    direct_member();

            if (!local) {
                return shm_runtime_v2_result::
                    invalid_input;
            }

            const auto appended =
                append_member(
                    current_type,
                    local.value(),
                    pending_static);

            if (appended !=
                shm_runtime_v2_result::
                    success) {

                return appended;
            }
        }
        else {
            endpoint_path_record path;

            if (!project.endpoint_path(
                    endpoint.member.path(),
                    path) ||
                path.root_type !=
                    object_value.type) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            for (std::uint32_t index = 0;
                 index < path.steps.count;
                 ++index) {

                endpoint_path_step step;

                if (!project.endpoint_path_step_at(
                        static_cast<std::size_t>(
                            path.steps.begin) +
                            index,
                        step)) {

                    return shm_runtime_v2_result::
                        invalid_input;
                }

                shm_runtime_v2_result result =
                    shm_runtime_v2_result::
                        invalid_input;

                switch (step.kind) {
                case endpoint_path_step_kind::
                    member:
                    result =
                        append_member(
                            current_type,
                            step.value,
                            pending_static);
                    break;

                case endpoint_path_step_kind::
                    base:
                    result =
                        append_base(
                            current_type,
                            step.value,
                            pending_static);
                    break;

                case endpoint_path_step_kind::
                    array_index:
                    result =
                        append_array(
                            current_type,
                            step.value,
                            pending_static);
                    break;

                case endpoint_path_step_kind::
                    dereference: {
                    type_ref referent;

                    if (step.value != 0 ||
                        !reference_referent(
                            current_type,
                            referent, true)) {

                        return shm_runtime_v2_result::
                            invalid_input;
                    }

                    result =
                        append_dereference(
                            program,
                            pending_static);

                    if (result ==
                        shm_runtime_v2_result::
                            success) {

                        current_type =
                            referent;
                    }

                    break;
                }
                }

                if (result !=
                    shm_runtime_v2_result::
                        success) {

                    return result;
                }
            }

            if (current_type !=
                path.value_type) {

                return shm_runtime_v2_result::
                    invalid_input;
            }
        }

        program.tail =
            pending_static;

        type_ref ignored;

        program.final_reference =
            reference_referent(
                current_type,
                ignored, pointer_target);

        if (resolved_type != nullptr) {
            *resolved_type =
                current_type;
        }

        recipe = {object_value.type, endpoint.member, current_type, pointer_target, program};
        return shm_runtime_v2_result::
            success;
    }

    template <typename T>
    [[nodiscard]] static bool integer_value(
        construction_value construction,
        T& value) noexcept {

        static_assert(
            std::is_integral_v<T>);

        value = {};

        if (construction.kind ==
            construction_kind::zero) {

            return true;
        }

        if (construction.kind ==
            construction_kind::
                signed_integer) {

            const auto source =
                std::bit_cast<std::int64_t>(
                    construction.bits());

            if constexpr (
                std::is_signed_v<T>) {

                if (source <
                        static_cast<std::int64_t>(
                            (std::numeric_limits<
                                T>::min)()) ||
                    source >
                        static_cast<std::int64_t>(
                            (std::numeric_limits<
                                T>::max)())) {

                    return false;
                }
            }
            else {
                if (source < 0 ||
                    static_cast<std::uint64_t>(
                        source) >
                        static_cast<std::uint64_t>(
                            (std::numeric_limits<
                                T>::max)())) {

                    return false;
                }
            }

            value =
                static_cast<T>(
                    source);

            return true;
        }

        if (construction.kind ==
            construction_kind::
                unsigned_integer) {

            const auto source =
                construction.bits();

            if (source >
                static_cast<std::uint64_t>(
                    (std::numeric_limits<
                        T>::max)())) {

                return false;
            }

            value =
                static_cast<T>(
                    source);

            return true;
        }

        return false;
    }

    template <typename T>
    [[nodiscard]] static
    shm_runtime_v2_result encode_native(
        const T& value,
        shm_runtime_v2::
            initialization_plan& plan) noexcept {

        static_assert(
            std::is_trivially_copyable_v<T>);
        static_assert(sizeof(T) <= 16);

        plan.value = {};
        std::memcpy(
            plan.value.data(),
            &value,
            sizeof(T));

        plan.size =
            static_cast<std::uint8_t>(
                sizeof(T));

        return shm_runtime_v2_result::
            success;
    }

    template <typename T>
    [[nodiscard]] static
    shm_runtime_v2_result encode_integer(
        construction_value construction,
        shm_runtime_v2::
            initialization_plan& plan) noexcept {

        T value{};

        return integer_value(
                   construction,
                   value)
            ? encode_native(
                value,
                plan)
            : shm_runtime_v2_result::
                invalid_input;
    }

    template <typename T>
    [[nodiscard]] static
    shm_runtime_v2_result encode_real(
        construction_value construction,
        shm_runtime_v2::
            initialization_plan& plan) noexcept {

        T value{};

        switch (construction.kind) {
        case construction_kind::zero:
            break;

        case construction_kind::
            signed_integer:
            value =
                static_cast<T>(
                    std::bit_cast<std::int64_t>(
                        construction.bits()));
            break;

        case construction_kind::
            unsigned_integer:
            value =
                static_cast<T>(
                    construction.bits());
            break;

        case construction_kind::real:
            value =
                static_cast<T>(
                    std::bit_cast<double>(
                        construction.bits()));
            break;

        case construction_kind::
            member_binding:
        case construction_kind::
            object_binding:
        case construction_kind::
            unsupported:
            return shm_runtime_v2_result::
                invalid_input;
        }

        return encode_native(
            value,
            plan);
    }

    [[nodiscard]] static bool
    zero_pointer_construction(
        construction_value construction) noexcept {

        if (construction.kind ==
            construction_kind::zero) {

            return true;
        }

        if (construction.kind ==
                construction_kind::
                    signed_integer ||
            construction.kind ==
                construction_kind::
                    unsigned_integer) {

            return construction.bits() == 0;
        }

        return false;
    }

    [[nodiscard]] shm_runtime_v2_result
    encode_pointer_zero(
        construction_value construction,
        shm_runtime_v2::
            initialization_plan& plan) const noexcept {

        if (!zero_pointer_construction(
                construction)) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        abi_properties properties;

        if (!abi_layout_properties(
                abi.target,
                properties) ||
            (properties.pointer_size != 4 &&
             properties.pointer_size != 8)) {

            return shm_runtime_v2_result::
                incompatible_abi;
        }

        plan.value = {};
        plan.size = static_cast<std::uint8_t>(properties.pointer_size);

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    encode_initialization(
        type_ref type,
        construction_value construction,
        shm_runtime_v2::
            initialization_plan& plan) noexcept {

        if (construction.kind == construction_kind::byte_array) {
            if (!construction_compatible(project, type, construction) || !valid_byte_array_value(project, construction))
                return shm_runtime_v2_result::invalid_input;
            const auto data = project.string(construction.low);
            const auto mask = project.string(construction.high);
            const auto count = output.initialization_bytes.size();
            if (count + data.size() + mask.size() > (std::numeric_limits<std::uint32_t>::max)())
                return shm_runtime_v2_result::overflow;
            const char_array_store store{static_cast<std::uint32_t>(count), static_cast<std::uint32_t>(data.size()),
                construction.operand, static_cast<std::uint32_t>(mask.size())};
            try {
                for (const auto bytes : {data, mask}) {
                    if (!bytes.empty()) output.initialization_bytes.insert(output.initialization_bytes.end(),
                        reinterpret_cast<const std::byte*>(bytes.data()), reinterpret_cast<const std::byte*>(bytes.data() + bytes.size()));
                }
            } catch (...) { return shm_runtime_v2_result::failed; }
            std::memcpy(plan.value.data(), &store, sizeof store);
            plan.size = 0;
            plan.byte_mask = 255;
            return shm_runtime_v2_result::success;
        }

        if (construction.kind == construction_kind::byte_patch) {
            if (!valid_construction(construction) || type.kind() != type_ref_kind::intrinsic ||
                type.payload() != static_cast<std::uint32_t>(intrinsic_type::char_type))
                return shm_runtime_v2_result::invalid_input;
            plan.value = {};
            const auto bits = construction.bits();
            std::memcpy(plan.value.data(), &bits, sizeof bits);
            plan.size = static_cast<std::uint8_t>(std::bit_width(construction.operand));
            plan.byte_mask = static_cast<std::uint8_t>(construction.operand);
            return shm_runtime_v2_result::success;
        }

        derived_type_record derived;

        for (;;) {
            if (!project.derived(
                    type,
                    derived)) {

                break;
            }

            if (derived.kind ==
                derived_type_kind::
                    const_qualified) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            if (derived.kind ==
                derived_type_kind::
                    volatile_qualified) {

                type =
                    derived.child;

                continue;
            }

            break;
        }

        auto storage_type = type.kind() == type_ref_kind::intrinsic
            ? static_cast<intrinsic_type>(type.payload()) : intrinsic_type::none;
        if (type.kind() == type_ref_kind::named) {
            type_entry entry;
            if (project.type(project.type_location(type), entry) &&
                entry.scalar_named()) storage_type = entry.storage_intrinsic();
        }
        if (storage_type != intrinsic_type::none) {
            switch (storage_type) {

            case intrinsic_type::bool_type: {
                bool value = false;

                switch (construction.kind) {
                case construction_kind::zero:
                    break;

                case construction_kind::
                    signed_integer:
                    value =
                        std::bit_cast<
                            std::int64_t>(
                                construction.bits()) !=
                        0;
                    break;

                case construction_kind::
                    unsigned_integer:
                    value =
                        construction.bits() !=
                        0;
                    break;

                case construction_kind::real:
                    value =
                        std::bit_cast<double>(
                            construction.bits()) !=
                        0.0;
                    break;

                case construction_kind::
                    member_binding:
                case construction_kind::
                    object_binding:
                case construction_kind::
                    unsupported:
                    return shm_runtime_v2_result::
                        invalid_input;
                }

                return encode_native(
                    value,
                    plan);
            }

            case intrinsic_type::char_type:
                return encode_integer<char>(
                    construction,
                    plan);
            case intrinsic_type::signed_char:
                return encode_integer<
                    signed char>(
                        construction,
                        plan);
            case intrinsic_type::unsigned_char:
                return encode_integer<
                    unsigned char>(
                        construction,
                        plan);
            case intrinsic_type::wchar_type:
                return encode_integer<wchar_t>(
                    construction,
                    plan);
            case intrinsic_type::char8_type:
                return encode_integer<char8_t>(
                    construction,
                    plan);
            case intrinsic_type::char16_type:
                return encode_integer<char16_t>(
                    construction,
                    plan);
            case intrinsic_type::char32_type:
                return encode_integer<char32_t>(
                    construction,
                    plan);
            case intrinsic_type::signed_short:
                return encode_integer<short>(
                    construction,
                    plan);
            case intrinsic_type::unsigned_short:
                return encode_integer<
                    unsigned short>(
                        construction,
                        plan);
            case intrinsic_type::signed_int:
                return encode_integer<int>(
                    construction,
                    plan);
            case intrinsic_type::unsigned_int:
                return encode_integer<
                    unsigned int>(
                        construction,
                        plan);
            case intrinsic_type::signed_long:
                return encode_integer<long>(
                    construction,
                    plan);
            case intrinsic_type::unsigned_long:
                return encode_integer<
                    unsigned long>(
                        construction,
                        plan);
            case intrinsic_type::signed_long_long:
                return encode_integer<
                    long long>(
                        construction,
                        plan);
            case intrinsic_type::unsigned_long_long:
                return encode_integer<
                    unsigned long long>(
                        construction,
                        plan);
            case intrinsic_type::float_type:
                return encode_real<float>(
                    construction,
                    plan);
            case intrinsic_type::double_type:
                return encode_real<double>(
                    construction,
                    plan);
            case intrinsic_type::long_double_type:
                return encode_real<long double>(
                    construction,
                    plan);
            case intrinsic_type::nullptr_type:
                return encode_pointer_zero(
                    construction,
                    plan);
            case intrinsic_type::void_type:
                return shm_runtime_v2_result::
                    unsupported_type;
            case intrinsic_type::none:
                return shm_runtime_v2_result::
                    invalid_input;
            }
        }

        if (type.kind() ==
            type_ref_kind::derived &&
            project.derived(
                type,
                derived) &&
            derived.kind ==
                derived_type_kind::pointer) {

            return encode_pointer_zero(
                construction,
                plan);
        }

        return shm_runtime_v2_result::
            invalid_input;
    }

    const compiled_project_view& project;
    const server_abi_configuration& abi;
    const shm_layout& layout;
    shm_runtime_v2& output;
    shm_runtime_v2_physical_plan_telemetry*
        telemetry = nullptr;
    bool stage_publish_links = false;
};


namespace {

struct runtime_plan_parallel_job final {
    const compiled_project_view& project;
    const server_abi_configuration& abi;
    const shm_layout& layout;

    shm_runtime_v2 links;
    shm_runtime_v2 initializations;

    shm_runtime_v2_physical_plan_telemetry*
        telemetry = nullptr;
    bool stage_publish_links = false;

    std::array<
        shm_runtime_v2_result,
        2> results{
            shm_runtime_v2_result::failed,
            shm_runtime_v2_result::failed,
        };

    static void run(
        void* context,
        std::size_t lane) noexcept {

        auto& job =
            *static_cast<
                runtime_plan_parallel_job*>(
                    context);

        if (lane >= 2) {
            return;
        }

        try {
            if (lane == 0) {
                shm_runtime_v2_link_builder builder{
                    job.project,
                    job.abi,
                    job.layout,
                    job.links,
                    job.telemetry,
                    job.stage_publish_links,
                };

                job.results[0] =
                    builder.build_links_only();
            }
            else {
                shm_runtime_v2_link_builder builder{
                    job.project,
                    job.abi,
                    job.layout,
                    job.initializations,
                    job.telemetry,
                };

                job.results[1] =
                    builder.
                        build_initializations_only();
            }
        }
        catch (...) {
            job.results[lane] =
                shm_runtime_v2_result::failed;
        }
    }
};

constexpr std::array<std::byte, 8>
    shm_runtime_v2_execution_magic{
        std::byte{'S'}, std::byte{'E'}, std::byte{'R'}, std::byte{'V'},
        std::byte{'2'}, std::byte{'E'}, std::byte{'X'}, std::byte{'1'},
    };

constexpr std::uint32_t
    shm_runtime_v2_execution_version = 2;

struct shm_runtime_v2_execution_header final {
    std::array<std::byte, 8> magic{};
    std::uint32_t version = 0;
    std::uint32_t reserved0 = 0;

    std::uint64_t live_links = 0;
    std::uint64_t link_dereferences = 0;
    std::uint64_t initializations = 0;
    std::uint64_t endpoint_programs = 0;
    std::uint64_t endpoint_dereferences = 0;
    std::uint64_t reserved1 = 0;
};

static_assert(
    sizeof(shm_runtime_v2_execution_header) == 64);

template <typename T>
[[nodiscard]] bool runtime_const_records(
    std::span<const std::byte> bytes,
    std::span<const T>& output) noexcept {

    output = {};

    if (bytes.size() % sizeof(T) != 0 ||
        (bytes.data() != nullptr &&
         reinterpret_cast<std::uintptr_t>(
             bytes.data()) %
             alignof(T) != 0)) {
        return false;
    }

    output = {
        reinterpret_cast<const T*>(
            bytes.data()),
        bytes.size() / sizeof(T),
    };

    return true;
}

template <typename T>
[[nodiscard]] bool runtime_mutable_records(
    std::span<std::byte> bytes,
    std::span<T>& output) noexcept {

    output = {};

    if (bytes.size() % sizeof(T) != 0 ||
        (bytes.data() != nullptr &&
         reinterpret_cast<std::uintptr_t>(
             bytes.data()) %
             alignof(T) != 0)) {
        return false;
    }

    output = {
        reinterpret_cast<T*>(
            bytes.data()),
        bytes.size() / sizeof(T),
    };

    return true;
}

}

std::size_t
shm_runtime_v2::link_slot_count() const noexcept {

    return persisted_physical_value
        ? persisted_links.size()
        : links.size();
}

bool shm_runtime_v2::link_program_at(
    std::size_t index,
    endpoint_program& source,
    endpoint_program& target,
    bool& live) const noexcept {

    source = {};
    target = {};
    live = false;

    if (!persisted_physical_value) {
        if (index >= links.size()) {
            return false;
        }

        const auto& plan =
            links[index];

        source = plan.source;
        target = plan.target;
        live = plan.live;
        return true;
    }

    if (index >=
        persisted_links.size()) {
        return false;
    }

    const auto& physical =
        persisted_links[index];

    if ((physical.flags &
            ~(shm_runtime_v2_physical_link_live |
              shm_runtime_v2_physical_link_source_reference)) !=
            0 ||
        physical.reserved != 0) {
        return false;
    }

    live =
        (physical.flags &
            shm_runtime_v2_physical_link_live) != 0;

    if (!live) {
        return
            physical.source == 0 &&
            physical.target == 0 &&
            physical.source_program == 0 &&
            physical.target_program == 0 &&
            physical.flags == 0;
    }

    const auto decode =
        [&](shm_offset direct,
            std::uint32_t program_slot,
            bool final_reference,
            endpoint_program& output_program) noexcept {

            output_program = {};
            output_program.final_reference =
                final_reference;

            if (program_slot == 0) {
                output_program.root =
                    direct;
                return true;
            }

            if (program_slot >
                persisted_endpoint_programs.size()) {
                return false;
            }

            const auto& program =
                persisted_endpoint_programs[
                    program_slot - 1];

            output_program.root =
                program.root;
            output_program.tail =
                program.tail;
            output_program.dereference_begin =
                program.dereference_begin;
            output_program.dereference_count =
                program.dereference_count;

            return true;
        };

    return
        decode(
            physical.source,
            physical.source_program,
            (physical.flags &
                shm_runtime_v2_physical_link_source_reference) != 0,
            source) &&
        decode(
            physical.target,
            physical.target_program,
            true,
            target);
}

shm_runtime_v2::link_state*
shm_runtime_v2::link_state_at(
    std::size_t index) noexcept {

    if (persisted_physical_value) {
        return index <
                persisted_link_states.size()
            ? &persisted_link_states[index]
            : nullptr;
    }

    return index < links.size()
        ? &links[index].state
        : nullptr;
}

bool shm_runtime_v2::set_link_target_slot(
    std::size_t index,
    shm_offset value) noexcept {

    if (persisted_physical_value) {
        if (index >=
            persisted_link_target_slots.size()) {
            return false;
        }

        persisted_link_target_slots[index] =
            value;

        return true;
    }

    if (index >= links.size()) {
        return false;
    }

    links[index].target_slot =
        value;

    return true;
}

bool shm_runtime_v2::link_target_slot_at(
    std::size_t index,
    shm_offset& value) const noexcept {

    value = 0;

    if (persisted_physical_value) {
        if (index >=
            persisted_link_target_slots.size()) {
            return false;
        }

        value =
            persisted_link_target_slots[index];

        return true;
    }

    if (index >= links.size()) {
        return false;
    }

    value =
        links[index].target_slot;

    return true;
}

bool shm_runtime_v2::initialization_program_at(
    std::size_t index,
    initialization_plan& value) const noexcept {

    value = {};

    if (!persisted_physical_value) {
        if (index >= initializations.size()) {
            return false;
        }

        value =
            initializations[index];

        return true;
    }

    if (index >=
        persisted_initializations.size()) {
        return false;
    }

    const auto& physical =
        persisted_initializations[index];

    if ((physical.size == 0 ? physical.byte_mask != 255 :
        (physical.size > physical.value.size() ||
         (physical.byte_mask != 0 && (physical.size > 8 || (physical.byte_mask >> physical.size) != 0)))) ||
        physical.padding[0] != 0 || physical.padding[1] != 0) {
        return false;
    }

    value.value =
        physical.value;
    value.size =
        physical.size;
    value.byte_mask = physical.byte_mask;
    value.target.final_reference =
        false;

    if (physical.target_program == 0) {
        value.target.root =
            physical.target;
        return true;
    }

    if (physical.target_program >
        persisted_endpoint_programs.size()) {
        return false;
    }

    const auto& program =
        persisted_endpoint_programs[
            physical.target_program - 1];

    value.target.root =
        program.root;
    value.target.tail =
        program.tail;
    value.target.dereference_begin =
        program.dereference_begin;
    value.target.dereference_count =
        program.dereference_count;

    return true;
}

std::size_t
shm_runtime_v2::endpoint_dereference_count_total() const noexcept {

    return persisted_physical_value
        ? persisted_endpoint_dereferences.size()
        : endpoint_dereferences.size();
}

bool shm_runtime_v2::endpoint_dereference_at(
    std::size_t index,
    shm_offset& value) const noexcept {

    value = 0;

    if (persisted_physical_value) {
        if (index >=
            persisted_endpoint_dereferences.size()) {
            return false;
        }

        value =
            persisted_endpoint_dereferences[index];

        return true;
    }

    if (index >=
        endpoint_dereferences.size()) {
        return false;
    }

    value =
        endpoint_dereferences[index];

    return true;
}

bool shm_runtime_v2::physical_counts(shm_runtime_v2_physical_counts& output) const noexcept {
    output = {};
    if (persisted_physical_value) return false;
    output.link_slots = staged_physical_links
        ? (staged_packed_links ? packed_links.size() : staged_links.size()) : links.size();
    if (staged_physical_links) output.endpoint_programs = staged_programs.size();
    output.initializations = initializations.size();
    output.dereferences = endpoint_dereferences.size();
    output.initialization_bytes = initialization_bytes.size();
    for (const auto& link : links) {
        if (!link.live) continue;
        output.endpoint_programs += link.source.dereference_count != 0;
        output.endpoint_programs += link.target.dereference_count != 0;
    }
    for (const auto& value : initializations)
        output.endpoint_programs += value.target.dereference_count != 0;
    output.compact_links = compact_link_offsets && output.endpoint_programs < shm_runtime_v2_compact_limit;
    return true;
}

shm_runtime_v2_result prepare_shm_runtime_v2_physical_plan(
    const compiled_project_view& project,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    shm_runtime_v2& runtime,
    shm_runtime_v2_physical_plan_telemetry*
        telemetry,
    bool stage_publish_links) noexcept {

    runtime = shm_runtime_v2{};

    if (telemetry != nullptr) {
        *telemetry = {};
    }

    try {
        if (!rpp01::inner_serial() && execution_lane_capacity() >= 2) {
            runtime_plan_parallel_job job{
                project,
                abi,
                layout,
                {},
                {},
                telemetry,
                stage_publish_links,
            };

            execution_lanes lanes;

            const auto started =
                rpp01::measured("inner_start", [&]() { return lanes.start(2); });

            if (succeeded(started)) {
                const auto ran =
                    rpp01::measured("inner_dispatch", [&]() { return lanes.run(
                        2,
                        runtime_plan_parallel_job::run,
                        &job); });

                if (succeeded(ran)) {
                    rpp01::lanes("inner", 2);
                    if (job.results[0] !=
                        shm_runtime_v2_result::
                            success) {

                        runtime = shm_runtime_v2{};
                        return job.results[0];
                    }

                    if (job.results[1] !=
                        shm_runtime_v2_result::
                            success) {

                        runtime = shm_runtime_v2{};
                        return job.results[1];
                    }

                    const auto merged =
                        rpp01::measured("inner_merge", [&]() { return shm_runtime_v2_link_builder::
                            merge_parallel(
                                std::move(
                                    job.links),
                                std::move(
                                    job.initializations),
                                runtime,
                                telemetry); });

                    if (merged !=
                        shm_runtime_v2_result::
                            success) {

                        runtime = shm_runtime_v2{};
                    }

                    return merged;
                }
            }
        }

        // Execution-lane creation/dispatch is an optimization boundary.
        // Preserve the exact sequential producer as the correctness fallback.
        rpp01::lanes("inner", 1);
        shm_runtime_v2_link_builder builder{
            project,
            abi,
            layout,
            runtime,
            telemetry,
            stage_publish_links,
        };

        const auto built =
            builder.build();

        if (built !=
            shm_runtime_v2_result::success) {

            runtime = shm_runtime_v2{};
            return built;
        }
    }
    catch (...) {
        runtime = shm_runtime_v2{};

        if (telemetry != nullptr) {
            *telemetry = {};
        }

        return shm_runtime_v2_result::failed;
    }

    return shm_runtime_v2_result::success;
}

shm_runtime_v2_result encode_shm_runtime_v2_physical_columns(
    const compiled_project_view& project,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> compiled_image) noexcept {
    shm_runtime_v2 runtime;
    const auto prepared = prepare_shm_runtime_v2_physical_plan(project, abi, layout, runtime);
    return prepared == shm_runtime_v2_result::success
        ? encode_shm_runtime_v2_physical_columns(runtime, layout, compiled_image) : prepared;
}

shm_runtime_v2_result encode_shm_runtime_v2_physical_columns(
    const shm_runtime_v2& runtime,
    const shm_layout& layout,
    std::span<std::byte> compiled_image) noexcept {

    const auto section =
        [&](compiled_project_section kind) noexcept {
            return
                runtime_project_mutable_section(
                    compiled_image,
                    kind);
        };

    const auto byte_destination = section(compiled_project_section::runtime_initialization_bytes);
    if (byte_destination.size() != runtime.initialization_bytes.size()) return shm_runtime_v2_result::invalid_input;
    if (!byte_destination.empty()) std::memcpy(byte_destination.data(), runtime.initialization_bytes.data(), byte_destination.size());

    std::span<shm_runtime_v2_execution_header>
        header;
    const auto links = section(compiled_project_section::link_runtime);
    const auto link_count = runtime.staged_physical_links
        ? (runtime.staged_packed_links ? runtime.packed_links.size() : runtime.staged_links.size())
        : runtime.links.size();
    const bool compact_links = links.size() == link_count * sizeof(shm_runtime_v2_compact_link);
    if (!compact_links && links.size() != link_count * sizeof(shm_runtime_v2_physical_link))
        return shm_runtime_v2_result::invalid_input;
    const auto write_link = [&](std::size_t index, const shm_runtime_v2_physical_link& link) {
        if (compact_links) {
            shm_runtime_v2_compact_link packed;
            if (!pack_shm_runtime_v2_link(link, packed)) return false;
            std::memcpy(links.data() + index * sizeof packed, &packed, sizeof packed);
        } else std::memcpy(links.data() + index * sizeof link, &link, sizeof link);
        return true;
    };
    std::span<shm_runtime_v2_physical_initialization>
        initializations;
    std::span<shm_runtime_v2_physical_endpoint_program>
        programs;
    std::span<shm_offset>
        dereferences;

    if (!runtime_mutable_records(
            section(
                compiled_project_section::
                    runtime_execution_header),
            header) ||
        header.size() != 1 ||
        !runtime_mutable_records(
            section(
                compiled_project_section::
                    initialization_runtime),
            initializations) ||
        initializations.size() !=
            runtime.initializations.size() ||
        !runtime_mutable_records(
            section(
                compiled_project_section::
                    runtime_endpoint_programs),
            programs) ||
        !runtime_mutable_records(
            section(
                compiled_project_section::
                    runtime_endpoint_dereferences),
            dereferences) ||
        dereferences.size() !=
            runtime.endpoint_dereferences.size()) {

        return shm_runtime_v2_result::
            invalid_input;
    }


    std::fill(
        initializations.begin(),
        initializations.end(),
        shm_runtime_v2_physical_initialization{});

    std::fill(
        programs.begin(),
        programs.end(),
        shm_runtime_v2_physical_endpoint_program{});

    std::copy(
        runtime.endpoint_dereferences.begin(),
        runtime.endpoint_dereferences.end(),
        dereferences.begin());

    std::size_t program_cursor = 0;
    if (runtime.staged_physical_links) {
        if (!runtime.links.empty() || runtime.staged_programs.size() > programs.size())
            return shm_runtime_v2_result::invalid_input;
        std::copy(runtime.staged_programs.begin(), runtime.staged_programs.end(), programs.begin());
        program_cursor = runtime.staged_programs.size();
        if (runtime.staged_packed_links) {
            if (!runtime.staged_links.empty()) return shm_runtime_v2_result::invalid_input;
            if (compact_links) {
                // Already validated by the existing packer, in original WHERE order.
                if (!links.empty()) std::memcpy(links.data(), runtime.packed_links.data(), links.size());
            } else {
                // Initialization programs can make the final total too large for
                // compact encoding. Preserve the original wire-format selection.
                for (std::size_t index = 0; index < runtime.packed_links.size(); ++index) {
                    if (!write_link(index, unpack_shm_runtime_v2_link(runtime.packed_links[index])))
                        return shm_runtime_v2_result::invalid_input;
                }
            }
        } else {
            if (!runtime.packed_links.empty()) return shm_runtime_v2_result::invalid_input;
            for (std::size_t index = 0; index < runtime.staged_links.size(); ++index) {
                if (!write_link(index, runtime.staged_links[index])) return shm_runtime_v2_result::invalid_input;
            }
        }
    }

    const auto encode_endpoint =
        [&](const shm_runtime_v2::endpoint_program& input,
            shm_offset& direct,
            std::uint32_t& program_slot)
            -> bool {

            direct = 0;
            program_slot = 0;

            if (input.dereference_count == 0) {
                if (input.root >=
                        layout.size() ||
                    input.tail >
                        layout.size() -
                            input.root) {
                    return false;
                }

                const auto position =
                    input.root +
                    input.tail;

                if (position >=
                    layout.size()) {
                    return false;
                }

                direct = position;
                return true;
            }

            if (program_cursor >=
                    programs.size() ||
                input.dereference_begin >
                    dereferences.size() ||
                input.dereference_count >
                    dereferences.size() -
                        input.dereference_begin ||
                program_cursor >=
                    static_cast<std::size_t>(
                        (std::numeric_limits<
                            std::uint32_t>::max)())) {
                return false;
            }

            programs[program_cursor] = {
                input.root,
                input.tail,
                input.dereference_begin,
                input.dereference_count,
            };

            program_slot =
                static_cast<std::uint32_t>(
                    program_cursor + 1);

            ++program_cursor;

            return true;
        };

    for (std::size_t index = 0;
         index < runtime.links.size();
         ++index) {

        const auto& source =
            runtime.links[index];

        shm_runtime_v2_physical_link target{};
        if (!source.live) {
            if (!write_link(index, target)) return shm_runtime_v2_result::invalid_input;
            continue;
        }

        if (!encode_endpoint(
                source.source,
                target.source,
                target.source_program) ||
            !encode_endpoint(
                source.target,
                target.target,
                target.target_program) ||
            !source.target.final_reference) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        target.flags =
            shm_runtime_v2_physical_link_live;

        if (source.source.final_reference) {
            target.flags |=
                shm_runtime_v2_physical_link_source_reference;
        }
        if (!write_link(index, target)) return shm_runtime_v2_result::invalid_input;
    }

    for (std::size_t index = 0;
         index < runtime.initializations.size();
         ++index) {

        const auto& source =
            runtime.initializations[index];

        auto& target =
            initializations[index];

        if (source.target.final_reference ||
            (source.size == 0 ? source.byte_mask != 255 : source.size > source.value.size()) ||
            !encode_endpoint(
                source.target,
                target.target,
                target.target_program)) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        target.value =
            source.value;
        target.size =
            source.size;
        target.byte_mask = source.byte_mask;
    }

    if (program_cursor !=
        programs.size()) {
        return shm_runtime_v2_result::
            invalid_input;
    }

    header.front() = {};
    header.front().magic =
        shm_runtime_v2_execution_magic;
    header.front().version =
        shm_runtime_v2_execution_version;
    header.front().live_links =
        runtime.live_link_count_value;
    header.front().link_dereferences =
        runtime.link_dereference_count_value;
    header.front().initializations =
        runtime.initializations.size();
    header.front().endpoint_programs =
        programs.size();
    header.front().endpoint_dereferences =
        dereferences.size();

    return shm_runtime_v2_result::success;
}

shm_runtime_v2_result
attach_shm_runtime_v2_physical_columns(
    const runtime_project_view& project,
    shm_runtime_v2& output) noexcept {

    const auto records =
        []<typename T>(
            std::span<const std::byte> bytes) noexcept {

            return std::span<const T>{
                reinterpret_cast<const T*>(
                    bytes.data()),
                bytes.size() /
                    sizeof(T),
            };
        };

    const auto header =
        records.template operator()<
            shm_runtime_v2_execution_header>(
                project.section(
                    compiled_project_section::
                        runtime_execution_header));

    if (header.size() != 1) return shm_runtime_v2_result::invalid_input;
    const auto& value = header.front();

    output.persisted_initialization_bytes = project.section(compiled_project_section::runtime_initialization_bytes);

    output.persisted_links.assign(project.section(compiled_project_section::link_runtime),
        project.record_size(compiled_project_section::link_runtime));

    output.persisted_initializations =
        records.template operator()<
            shm_runtime_v2_physical_initialization>(
                project.section(
                    compiled_project_section::
                        initialization_runtime));

    output.persisted_endpoint_programs =
        records.template operator()<
            shm_runtime_v2_physical_endpoint_program>(
                project.section(
                    compiled_project_section::
                        runtime_endpoint_programs));

    output.persisted_endpoint_dereferences =
        records.template operator()<
            shm_offset>(
                project.section(
                    compiled_project_section::
                        runtime_endpoint_dereferences));

    if (value.magic != shm_runtime_v2_execution_magic ||
        value.version != shm_runtime_v2_execution_version || value.reserved0 || value.reserved1 ||
        value.live_links > output.persisted_links.size() ||
        value.initializations != output.persisted_initializations.size() ||
        value.endpoint_programs != output.persisted_endpoint_programs.size() ||
        value.endpoint_dereferences != output.persisted_endpoint_dereferences.size() ||
        value.link_dereferences > value.endpoint_dereferences)
        return shm_runtime_v2_result::invalid_input;

    try {
        output.persisted_link_states.assign(
            output.persisted_links.size(),
            shm_runtime_v2::
                link_state::prepared);

        output.persisted_link_target_slots.assign(
            output.persisted_links.size(),
            0);
    }
    catch (...) {
        return shm_runtime_v2_result::
            failed;
    }

    output.live_link_count_value =
        static_cast<std::size_t>(
            value.live_links);

    output.link_dereference_count_value =
        static_cast<std::size_t>(
            value.link_dereferences);

    output.persisted_physical_value = true;

    return shm_runtime_v2_result::
        success;
}


class shm_runtime_v2_link_executor final {
public:
    shm_runtime_v2_link_executor(
        shm_runtime_v2& runtime,
        const server_abi_configuration& abi,
        const shm_layout& layout,
        std::span<std::byte> shm,
        shm_runtime_v2_link_telemetry* telemetry,
        shm_runtime_v2_initialization_telemetry*
            initialization_telemetry = nullptr) noexcept
        : runtime(runtime),
          abi(abi),
          layout(layout),
          shm(shm),
          telemetry(telemetry),
          initialization_telemetry(
              initialization_telemetry) {
    }

    [[nodiscard]] shm_runtime_v2_result mark(bool deferred = false) noexcept {

        const auto valid =
            validate();

        if (valid !=
            shm_runtime_v2_result::success) {

            return valid;
        }

        publish_shape();

        if (runtime.persisted_physical_value) {
            if (deferred) {
                return mark_persisted_complex_targets();
            }
            for (std::size_t index = 0;
                 index < runtime.persisted_links.size();
                 ++index) {

                const auto& link =
                    runtime.persisted_links[index];

                if ((link.flags &
                        shm_runtime_v2_physical_link_live) ==
                    0 || link.target_program != 0) {
                    continue;
                }

                auto& state =
                    runtime.persisted_link_states[index];

                if (state !=
                    shm_runtime_v2::
                        link_state::prepared) {

                    return shm_runtime_v2_result::
                        invalid_input;
                }

                shm_offset target_slot = 0;

                if (link.target_program == 0) {
                    target_slot =
                        link.target;
                }
                else {
                    const auto& physical_program =
                        runtime.persisted_endpoint_programs[
                            link.target_program - 1];

                    shm_runtime_v2::
                        endpoint_program target;

                    target.root =
                        physical_program.root;
                    target.tail =
                        physical_program.tail;
                    target.dereference_begin =
                        physical_program.dereference_begin;
                    target.dereference_count =
                        physical_program.dereference_count;
                    target.final_reference =
                        true;

                    const auto located =
                        endpoint_position(
                            target,
                            false,
                            target_slot);

                    if (located !=
                        shm_runtime_v2_result::
                            success) {
                        return located;
                    }
                }

                std::uint64_t stored = 0;

                if (!read_reference(
                        target_slot,
                        stored) ||
                    stored != 0) {

                    return shm_runtime_v2_result::
                        invalid_input;
                }

                const auto raw =
                    index + 1;

                if (raw == 0 ||
                    raw >
                        link_handle::
                            maximum_slot) {

                    return shm_runtime_v2_result::
                        invalid_input;
                }

                if (!write_word(
                        target_slot,
                        pending_value(
                            static_cast<
                                std::uint32_t>(
                                    raw)))) {

                    return shm_runtime_v2_result::
                        incompatible_abi;
                }

                runtime.persisted_link_target_slots[
                    index] =
                        target_slot;

                state =
                    shm_runtime_v2::
                        link_state::marked;

                if (telemetry != nullptr) {
                    ++telemetry->
                        targets_marked;
                }
            }

            return shm_runtime_v2_result::
                success;
        }

        for (std::size_t index = 0;
             index < runtime.links.size();
             ++index) {

            auto& plan =
                runtime.links[index];

            if (!plan.live ||
                (plan.target.dereference_count != 0) != deferred) {
                continue;
            }

            if (plan.state !=
                    shm_runtime_v2::
                        link_state::prepared ||
                !plan.target.final_reference) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            shm_offset target_slot = 0;

            const auto located =
                endpoint_position(
                    plan.target,
                    deferred,
                    target_slot);

            if (located !=
                shm_runtime_v2_result::
                    success) {

                return located;
            }

            std::uint64_t stored = 0;

            if (!read_reference(
                    target_slot,
                    stored) ||
                (stored != 0 && (!deferred || !runtime_address(stored)))) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            const auto raw =
                index + 1;

            if (raw == 0 ||
                raw >
                    link_handle::
                        maximum_slot) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            if (!write_word(
                    target_slot,
                    pending_value(
                        static_cast<
                            std::uint32_t>(
                                raw)))) {

                return shm_runtime_v2_result::
                    incompatible_abi;
            }

            plan.target_slot =
                target_slot;

            plan.resolved_source =
                invalid_offset();

            plan.state =
                shm_runtime_v2::
                    link_state::marked;

            if (telemetry != nullptr) {
                ++telemetry->
                    targets_marked;
            }
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    mark_persisted_direct_target_range(
        shm_offset target_begin,
        shm_offset target_end) noexcept {

        const auto valid =
            validate();

        if (valid !=
                shm_runtime_v2_result::success ||
            !runtime.persisted_physical_value ||
            target_begin > target_end ||
            target_end > layout.size()) {

            return valid !=
                    shm_runtime_v2_result::success
                ? valid
                : shm_runtime_v2_result::
                    invalid_input;
        }

        for (std::size_t index = 0;
             index < runtime.persisted_links.size();
             ++index) {

            const auto& link =
                runtime.persisted_links[index];

            if ((link.flags &
                    shm_runtime_v2_physical_link_live) ==
                    0 ||
                link.target_program != 0 ||
                link.target < target_begin ||
                link.target >= target_end) {

                continue;
            }

            auto& state =
                runtime.persisted_link_states[
                    index];

            if (state !=
                shm_runtime_v2::
                    link_state::prepared) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            std::uint64_t stored = 0;

            if (!read_reference(
                    link.target,
                    stored) ||
                stored != 0) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            const auto raw =
                index + 1;

            if (raw == 0 ||
                raw >
                    link_handle::
                        maximum_slot) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            if (!write_word(
                    link.target,
                    pending_value(
                        static_cast<
                            std::uint32_t>(
                                raw)))) {

                return shm_runtime_v2_result::
                    incompatible_abi;
            }

            runtime.persisted_link_target_slots[
                index] =
                    link.target;

            state =
                shm_runtime_v2::
                    link_state::marked;

            if (telemetry != nullptr) {
                ++telemetry->
                    targets_marked;
            }
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    mark_persisted_complex_targets() noexcept {

        const auto valid =
            validate();

        if (valid !=
                shm_runtime_v2_result::success ||
            !runtime.persisted_physical_value) {

            return valid !=
                    shm_runtime_v2_result::success
                ? valid
                : shm_runtime_v2_result::
                    invalid_input;
        }

        for (std::size_t index = 0;
             index < runtime.persisted_links.size();
             ++index) {

            const auto& link =
                runtime.persisted_links[index];

            if ((link.flags &
                    shm_runtime_v2_physical_link_live) ==
                    0 ||
                link.target_program == 0) {

                continue;
            }

            auto& state =
                runtime.persisted_link_states[
                    index];

            if (state !=
                shm_runtime_v2::
                    link_state::prepared) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            const auto& physical_program =
                runtime.persisted_endpoint_programs[
                    link.target_program - 1];

            shm_runtime_v2::
                endpoint_program target;

            target.root =
                physical_program.root;
            target.tail =
                physical_program.tail;
            target.dereference_begin =
                physical_program.dereference_begin;
            target.dereference_count =
                physical_program.dereference_count;
            target.final_reference =
                true;

            shm_offset target_slot = 0;

            const auto located =
                endpoint_position(
                    target,
                    true,
                    target_slot);

            if (located !=
                shm_runtime_v2_result::
                    success) {

                return located;
            }

            std::uint64_t stored = 0;

            if (!read_reference(target_slot, stored)) {
                return shm_runtime_v2_result::invalid_input;
            }
            if (stored != 0 && !runtime_address(stored)) {
                std::uint32_t pending = 0;
                return decode_pending(stored, pending)
                    ? shm_runtime_v2_result::conflicting_link_target
                    : shm_runtime_v2_result::invalid_input;
            }

            const auto raw =
                index + 1;

            if (raw == 0 ||
                raw >
                    link_handle::
                        maximum_slot) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            if (!write_word(
                    target_slot,
                    pending_value(
                        static_cast<
                            std::uint32_t>(
                                raw)))) {

                return shm_runtime_v2_result::
                    incompatible_abi;
            }

            runtime.persisted_link_target_slots[
                index] =
                    target_slot;

            state =
                shm_runtime_v2::
                    link_state::marked;

            if (telemetry != nullptr) {
                ++telemetry->
                    targets_marked;
            }
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    materialize() noexcept {

        const auto valid =
            validate();

        if (valid !=
            shm_runtime_v2_result::success) {

            return valid;
        }

        publish_shape();

        // Constructor reference defaults must exist before locating targets
        // through aliases. Direct targets were protected before construction.
        const auto deferred = mark(true);
        if (deferred != shm_runtime_v2_result::success) {
            return deferred;
        }

        if (runtime.persisted_physical_value) {
            const bool fast = properties.reference_size == 8;
            for (std::size_t index = 0;
                 index < runtime.persisted_links.size();
                 ++index) {
                const auto link = runtime.persisted_links[index];
                if ((link.flags & shm_runtime_v2_physical_link_live) == 0) continue;
                if (fast && try_resolve_fused_direct(index, link)) continue;
                shm_offset ignored = 0;
                const auto resolved = resolve_link(index, ignored);
                if (resolved != shm_runtime_v2_result::success) return resolved;
            }
            return shm_runtime_v2_result::success;
        }

        for (std::size_t index = 0;
             index < runtime.links.size();
             ++index) {

            if (!runtime.links[index].live) {
                continue;
            }

            shm_offset ignored = 0;

            const auto resolved =
                resolve_link(
                    index,
                    ignored);

            if (resolved !=
                shm_runtime_v2_result::
                    success) {

                return resolved;
            }
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result write_initialization(shm_offset target,
        const std::array<std::byte, 16>& value, unsigned size, unsigned mask) noexcept {
        if (size == 0 && mask == 255) {
            char_array_store store;
            std::memcpy(&store, value.data(), sizeof store);
            const std::span<const std::byte> bytes = runtime.persisted_physical_value
                ? runtime.persisted_initialization_bytes : std::span<const std::byte>{runtime.initialization_bytes};
            const auto count = std::uint64_t{store.length} + store.mask_length;
            if (!store.extent || store.length > store.extent || target > shm.size() || store.extent > shm.size() - target ||
                store.offset > bytes.size() || count > bytes.size() - store.offset ||
                store.mask_length > (std::uint64_t{store.extent} + 7) / 8)
                return shm_runtime_v2_result::invalid_input;
            const auto* data = bytes.empty() ? "" : reinterpret_cast<const char*>(bytes.data() + store.offset);
            if (store.mask_length && store.extent % 8 && store.mask_length == (std::uint64_t{store.extent} + 7) / 8 &&
                (static_cast<unsigned char>(data[store.length + store.mask_length - 1]) >> (store.extent % 8)))
                return shm_runtime_v2_result::invalid_input;
            return apply_char_array(shm.subspan(static_cast<std::size_t>(target), store.extent),
                {data, store.length}, {data + store.length, store.mask_length})
                ? shm_runtime_v2_result::success : shm_runtime_v2_result::invalid_input;
        }
        if (!size || size > value.size() || target > shm.size() || size > shm.size() - target ||
            (mask && (size > 8 || (mask >> size) != 0)))
            return shm_runtime_v2_result::invalid_input;
        auto* destination = shm.data() + static_cast<std::size_t>(target);
        if (!mask || mask == ((1u << size) - 1)) {
            std::memcpy(destination, value.data(), size);
        } else {
            for (unsigned i = 0; i < size; ++i)
                if (mask & (1u << i)) destination[i] = value[i];
        }
        return shm_runtime_v2_result::success;
    }

    [[nodiscard]] shm_runtime_v2_result
    materialize_initializations() noexcept {

        const auto valid =
            validate();

        if (valid !=
            shm_runtime_v2_result::success) {

            return valid;
        }

        if (initialization_telemetry != nullptr) {
            initialization_telemetry->
                initializations_prepared =
                    runtime.initialization_count();

            initialization_telemetry->
                endpoint_programs =
                    runtime.initialization_count();

            initialization_telemetry->
                dereference_steps =
                    runtime.
                        initialization_dereference_count();
        }

        if (runtime.persisted_physical_value) {
            for (std::size_t index = 0;
                 index <
                    runtime.persisted_initializations.size();
                 ++index) {

                const auto& initialization =
                    runtime.persisted_initializations[
                        index];

                if (initialization.padding[0] || initialization.padding[1])
                    return shm_runtime_v2_result::invalid_input;
                if (initialization.target_program == 0) {
                    const auto written = write_initialization(initialization.target,
                        initialization.value, initialization.size, initialization.byte_mask);
                    if (written != shm_runtime_v2_result::success) return written;

                    if (initialization_telemetry !=
                        nullptr) {

                        ++initialization_telemetry->
                            writes;
                    }

                    continue;
                }

                shm_runtime_v2::
                    initialization_plan decoded;

                if (!runtime.initialization_program_at(
                        index,
                        decoded)) {

                    return shm_runtime_v2_result::
                        invalid_input;
                }

                shm_offset target = 0;

                const auto located =
                    endpoint_position(
                        decoded.target,
                        false,
                        target);

                if (located !=
                    shm_runtime_v2_result::
                        success) {

                    return located;
                }

                const auto written = write_initialization(target,
                    decoded.value, decoded.size, decoded.byte_mask);
                if (written != shm_runtime_v2_result::success) return written;

                if (initialization_telemetry !=
                    nullptr) {

                    ++initialization_telemetry->
                        writes;
                }
            }

            return shm_runtime_v2_result::
                success;
        }

        for (const auto& initialization :
             runtime.initializations) {

            if ((initialization.size == 0 ? initialization.byte_mask != 255 :
                initialization.size > initialization.value.size()) ||
                initialization.target.
                    final_reference) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            shm_offset target = 0;

            const auto located =
                endpoint_position(
                    initialization.target,
                    false,
                    target);

            if (located !=
                    shm_runtime_v2_result::
                        success ||
                target >
                    layout.size() ||
                static_cast<shm_offset>(
                    initialization.size) >
                    layout.size() -
                        target) {

                return located ==
                        shm_runtime_v2_result::
                            success
                    ? shm_runtime_v2_result::
                        invalid_input
                    : located;
            }

            const auto written = write_initialization(target,
                initialization.value, initialization.size, initialization.byte_mask);
            if (written != shm_runtime_v2_result::success) return written;

            if (initialization_telemetry !=
                nullptr) {

                ++initialization_telemetry->
                    writes;
            }
        }

        return shm_runtime_v2_result::
            success;
    }


private:
    [[nodiscard]] static constexpr
    shm_offset invalid_offset() noexcept {

        return
            (std::numeric_limits<
                shm_offset>::max)();
    }

    void publish_shape() noexcept {

        if (telemetry == nullptr) {
            return;
        }

        telemetry->links_prepared =
            runtime.live_link_count_value;

        telemetry->endpoint_programs =
            runtime.live_link_count_value * 2;

        telemetry->dereference_steps =
            runtime.endpoint_dereference_count_total();
    }

    [[nodiscard]] shm_runtime_v2_result
    validate() noexcept {

        if (runtime.staged_physical_links) return shm_runtime_v2_result::invalid_input;
        if (!runtime.prepared() ||
            layout.target() !=
                abi.target ||
            layout.size() >
                shm.size() ||
            (layout.size() != 0 &&
             shm.data() == nullptr)) {

            return shm_runtime_v2_result::
                incompatible_abi;
        }

        if (!abi_layout_properties(
                abi.target,
                properties) ||
            (properties.reference_size != 4 &&
             properties.reference_size != 8)) {

            return shm_runtime_v2_result::
                incompatible_abi;
        }

        base_address =
            static_cast<std::uint64_t>(
                reinterpret_cast<
                    std::uintptr_t>(
                        shm.data()));

        mask =
            properties.reference_size == 4
            ? static_cast<std::uint64_t>(
                (std::numeric_limits<
                    std::uint32_t>::max)())
            : (std::numeric_limits<
                std::uint64_t>::max)();

        if (base_address == 0 ||
            base_address > mask) {

            return shm_runtime_v2_result::
                overflow;
        }

        if (layout.size() != 0) {
            const auto tail =
                layout.size() - 1;

            if (tail >
                mask -
                    base_address) {

                return shm_runtime_v2_result::
                    overflow;
            }

            const auto last =
                base_address +
                tail;

            const auto reserved_begin =
                mask -
                static_cast<std::uint64_t>(
                    link_handle::
                        maximum_slot);

            if (last >=
                reserved_begin) {

                return shm_runtime_v2_result::
                    overflow;
            }
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] bool add_offset(
        shm_offset base,
        shm_offset delta,
        shm_offset& output_value) const noexcept {

        output_value = 0;

        if (delta >
            (std::numeric_limits<
                shm_offset>::max)() -
                base) {

            return false;
        }

        const auto value =
            base +
            delta;

        if (value >=
            layout.size()) {

            return false;
        }

        output_value =
            value;

        return true;
    }

    [[nodiscard]] bool reference_fits(
        shm_offset offset) const noexcept {

        const auto size =
            static_cast<shm_offset>(
                properties.reference_size);

        return
            offset <=
                layout.size() &&
            size <=
                layout.size() -
                    offset;
    }

    [[nodiscard]] bool read_reference(
        shm_offset offset,
        std::uint64_t& value) const noexcept {

        value = 0;

        if (!reference_fits(
                offset)) {

            return false;
        }

        const auto* slot =
            shm.data() +
            static_cast<std::size_t>(
                offset);

        if (properties.reference_size == 4) {
            std::uint32_t word = 0;

            std::memcpy(
                &word,
                slot,
                sizeof(word));

            value = word;
            return true;
        }

        if (properties.reference_size == 8) {
            std::memcpy(
                &value,
                slot,
                sizeof(value));

            return true;
        }

        return false;
    }

    [[nodiscard]] bool write_word(
        shm_offset offset,
        std::uint64_t value) noexcept {

        if (!reference_fits(
                offset) ||
            value > mask) {

            return false;
        }

        auto* slot =
            shm.data() +
            static_cast<std::size_t>(
                offset);

        if (properties.reference_size == 4) {
            const auto word =
                static_cast<std::uint32_t>(
                    value);

            std::memcpy(
                slot,
                &word,
                sizeof(word));

            return true;
        }

        if (properties.reference_size == 8) {
            std::memcpy(
                slot,
                &value,
                sizeof(value));

            return true;
        }

        return false;
    }

    [[nodiscard]] std::uint64_t
    pending_value(
        std::uint32_t raw_link) const noexcept {

        return
            (~static_cast<std::uint64_t>(
                raw_link)) &
            mask;
    }

    [[nodiscard]] bool decode_pending(
        std::uint64_t value,
        std::uint32_t& raw_link) const noexcept {

        raw_link = 0;

        if (value > mask ||
            value == mask) {

            return false;
        }

        const auto decoded =
            (~value) &
            mask;

        if (decoded == 0 ||
            decoded >
                link_handle::
                    maximum_slot) {

            return false;
        }

        raw_link =
            static_cast<std::uint32_t>(
                decoded);

        return true;
    }

    [[nodiscard]] bool runtime_address(
        std::uint64_t value) const noexcept {

        return
            value >=
                base_address &&
            value -
                base_address <
                    layout.size();
    }

    [[nodiscard]] shm_runtime_v2_result
    reference_source(
        std::uint64_t value,
        shm_offset& output_value) noexcept {

        output_value = 0;

        if (runtime_address(
                value)) {

            output_value =
                value -
                base_address;

            return shm_runtime_v2_result::
                success;
        }

        std::uint32_t raw_link = 0;

        if (!decode_pending(
                value,
                raw_link) ||
            raw_link == 0 ||
            raw_link >
                runtime.link_slot_count()) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        if (telemetry != nullptr) {
            ++telemetry->
                recursive_resolutions;
        }

        return resolve_link(
            raw_link - 1,
            output_value);
    }

    [[nodiscard]] shm_runtime_v2_result
    endpoint_position(
        const shm_runtime_v2::
            endpoint_program& program,
        bool allow_pending,
        shm_offset& output_value) noexcept {

        output_value = 0;

        const auto dereference_count =
            runtime.
                endpoint_dereference_count_total();

        if (program.root >=
                layout.size() ||
            program.dereference_begin >
                dereference_count ||
            program.dereference_count >
                dereference_count -
                    program.
                        dereference_begin) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        auto current =
            program.root;

        for (std::uint32_t index = 0;
             index <
                 program.
                     dereference_count;
             ++index) {

            shm_offset delta = 0;

            if (!runtime.endpoint_dereference_at(
                    static_cast<std::size_t>(
                        program.
                            dereference_begin) +
                        index,
                    delta)) {
                return shm_runtime_v2_result::
                    invalid_input;
            }

            shm_offset slot = 0;

            if (!add_offset(
                    current,
                    delta,
                    slot)) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            std::uint64_t word = 0;

            if (!read_reference(
                    slot,
                    word)) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            if (telemetry != nullptr) {
                ++telemetry->
                    dereference_reads;
            }

            if (initialization_telemetry !=
                nullptr) {

                ++initialization_telemetry->
                    dereference_reads;
            }

            if (runtime_address(
                    word)) {

                current =
                    word -
                    base_address;

                continue;
            }

            if (!allow_pending) {
                return shm_runtime_v2_result::
                    invalid_input;
            }

            const auto resolved =
                reference_source(
                    word,
                    current);

            if (resolved !=
                shm_runtime_v2_result::
                    success) {

                return resolved;
            }
        }

        if (!add_offset(
                current,
                program.tail,
                output_value)) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    source_position(
        const shm_runtime_v2::
            endpoint_program& program,
        shm_offset& output_value) noexcept {

        shm_offset position = 0;

        const auto located =
            endpoint_position(
                program,
                true,
                position);

        if (located !=
            shm_runtime_v2_result::
                success) {

            return located;
        }

        if (!program.final_reference) {
            output_value =
                position;

            return shm_runtime_v2_result::
                success;
        }

        std::uint64_t word = 0;

        if (!read_reference(
                position,
                word)) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        if (telemetry != nullptr) {
            ++telemetry->
                dereference_reads;
        }

        return reference_source(
            word,
            output_value);
    }

    [[nodiscard]] bool try_resolve_fused_direct(
        std::size_t index,
        const shm_runtime_v2_physical_link& link) noexcept {
        if (link.source_program != 0 || link.target_program != 0 ||
            index >= link_handle::maximum_slot) return false;
        auto& state = runtime.persisted_link_states[index];
        if (state != shm_runtime_v2::link_state::marked) return false;
        const auto target = runtime.persisted_link_target_slots[index];
        if (target != link.target || !reference_fits(target)) return false;
        auto* slot = shm.data() + static_cast<std::size_t>(target);
        std::uint64_t stored = 0;
        std::memcpy(&stored, slot, sizeof(stored));
        if (stored != pending_value(static_cast<std::uint32_t>(index + 1)))
            return false;
        const bool source_reference =
            (link.flags & shm_runtime_v2_physical_link_source_reference) != 0;
        std::uint64_t value = 0;
        if (source_reference) {
            if (!reference_fits(link.source)) return false;
            std::memcpy(&value, shm.data() + static_cast<std::size_t>(link.source), sizeof(value));
            if (!runtime_address(value)) return false;
        } else {
            if (link.source >= layout.size()) return false;
            value = base_address + link.source;
        }
        std::memcpy(slot, &value, sizeof(value));
        state = shm_runtime_v2::link_state::resolved;
        if (telemetry != nullptr) {
            if (source_reference) ++telemetry->dereference_reads;
            ++telemetry->links_resolved;
        }
        return true;
    }

    [[nodiscard]] shm_runtime_v2_result
    resolve_persisted_direct_link(
        std::size_t index,
        const shm_runtime_v2_physical_link& link,
        shm_offset& output_value) noexcept {

        output_value = 0;

        auto& state =
            runtime.persisted_link_states[
                index];

        const auto target_slot =
            runtime.persisted_link_target_slots[
                index];

        if (state ==
            shm_runtime_v2::
                link_state::resolved) {

            std::uint64_t stored = 0;

            if (!read_reference(
                    target_slot,
                    stored) ||
                !runtime_address(
                    stored)) {

                return shm_runtime_v2_result::
                    invalid_input;
            }

            output_value =
                stored -
                base_address;

            return shm_runtime_v2_result::
                success;
        }

        if (state ==
            shm_runtime_v2::
                link_state::resolving) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        if (state !=
            shm_runtime_v2::
                link_state::marked) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        std::uint64_t stored = 0;

        if (!read_reference(
                target_slot,
                stored)) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        if (runtime_address(
                stored)) {

            state =
                shm_runtime_v2::
                    link_state::resolved;

            output_value =
                stored -
                base_address;

            return shm_runtime_v2_result::
                success;
        }

        std::uint32_t raw_pending = 0;

        if (!decode_pending(
                stored,
                raw_pending) ||
            raw_pending !=
                index + 1) {

            return shm_runtime_v2_result::
                invalid_input;
        }

        state =
            shm_runtime_v2::
                link_state::resolving;

        shm_offset source_slot =
            link.source;

        if ((link.flags &
                shm_runtime_v2_physical_link_source_reference) !=
            0) {

            std::uint64_t source_word = 0;

            if (!read_reference(
                    source_slot,
                    source_word)) {

                state =
                    shm_runtime_v2::
                        link_state::marked;

                return shm_runtime_v2_result::
                    invalid_input;
            }

            if (telemetry != nullptr) {
                ++telemetry->
                    dereference_reads;
            }

            const auto resolved =
                reference_source(
                    source_word,
                    source_slot);

            if (resolved !=
                shm_runtime_v2_result::
                    success) {

                state =
                    shm_runtime_v2::
                        link_state::marked;

                return resolved;
            }
        }

        if (!write_word(
                target_slot,
                base_address +
                    source_slot)) {

            state =
                shm_runtime_v2::
                    link_state::marked;

            return shm_runtime_v2_result::
                invalid_input;
        }

        state =
            shm_runtime_v2::
                link_state::resolved;

        output_value =
            source_slot;

        if (telemetry != nullptr) {
            ++telemetry->
                links_resolved;
        }

        return shm_runtime_v2_result::
            success;
    }

    [[nodiscard]] shm_runtime_v2_result
    resolve_link(
        std::size_t index,
        shm_offset& output_value) noexcept {

        output_value = 0;


        if (runtime.persisted_physical_value) {
            const auto& physical =
                runtime.persisted_links[
                    index];

            if (physical.source_program == 0 &&
                physical.target_program == 0) {

                return
                    resolve_persisted_direct_link(
                        index,
                        physical,
                        output_value);
            }
        }

        shm_runtime_v2::endpoint_program source;
        shm_runtime_v2::endpoint_program target;
        bool live = false;

        if (!runtime.link_program_at(
                index,
                source,
                target,
                live) ||
            !live) {
            return shm_runtime_v2_result::
                invalid_input;
        }

        auto* state =
            runtime.link_state_at(
                index);

        if (state == nullptr) {
            return shm_runtime_v2_result::
                invalid_input;
        }

        shm_offset target_slot = 0;

        if (!runtime.link_target_slot_at(
                index,
                target_slot) ||
            target_slot >=
                layout.size()) {
            return shm_runtime_v2_result::
                invalid_input;
        }

        if (*state ==
            shm_runtime_v2::
                link_state::resolved) {

            std::uint64_t stored = 0;

            if (!read_reference(
                    target_slot,
                    stored) ||
                !runtime_address(
                    stored)) {
                return shm_runtime_v2_result::
                    invalid_input;
            }

            output_value =
                stored -
                base_address;

            return shm_runtime_v2_result::
                success;
        }

        if (*state ==
            shm_runtime_v2::
                link_state::resolving) {
            return shm_runtime_v2_result::
                invalid_input;
        }

        if (*state !=
            shm_runtime_v2::
                link_state::marked) {
            return shm_runtime_v2_result::
                invalid_input;
        }

        std::uint64_t stored = 0;

        if (!read_reference(
                target_slot,
                stored)) {
            return shm_runtime_v2_result::
                invalid_input;
        }

        if (runtime_address(
                stored)) {

            *state =
                shm_runtime_v2::
                    link_state::resolved;

            output_value =
                stored -
                base_address;

            return shm_runtime_v2_result::
                success;
        }

        std::uint32_t raw_pending = 0;

        if (!decode_pending(
                stored,
                raw_pending) ||
            raw_pending !=
                index + 1) {
            return shm_runtime_v2_result::
                invalid_input;
        }

        *state =
            shm_runtime_v2::
                link_state::resolving;

        shm_offset source_slot = 0;

        const auto resolved =
            source_position(
                source,
                source_slot);

        if (resolved !=
            shm_runtime_v2_result::
                success) {

            *state =
                shm_runtime_v2::
                    link_state::marked;

            return resolved;
        }

        if (source_slot >=
                layout.size() ||
            source_slot >
                mask -
                    base_address ||
            !write_word(
                target_slot,
                base_address +
                    source_slot)) {

            *state =
                shm_runtime_v2::
                    link_state::marked;

            return shm_runtime_v2_result::
                invalid_input;
        }

        *state =
            shm_runtime_v2::
                link_state::resolved;

        output_value =
            source_slot;

        if (telemetry != nullptr) {
            ++telemetry->
                links_resolved;
        }

        return shm_runtime_v2_result::
            success;
    }

    shm_runtime_v2& runtime;
    const server_abi_configuration& abi;
    const shm_layout& layout;
    std::span<std::byte> shm;
    shm_runtime_v2_link_telemetry* telemetry = nullptr;
    shm_runtime_v2_initialization_telemetry*
        initialization_telemetry = nullptr;

    abi_properties properties{};
    std::uint64_t base_address = 0;
    std::uint64_t mask = 0;
};



shm_runtime_v2_result
prepare_shm_runtime_v2_persisted(
    const runtime_project_view& project,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    shm_runtime_v2& output,
    shm_runtime_v2_prepare_telemetry* telemetry) noexcept {

    output = shm_runtime_v2{};

    if (layout.target() != abi.target) {
        return shm_runtime_v2_result::incompatible_abi;
    }

    const auto result =
        attach_shm_type_batch_physical_columns(
            project,
            layout,
            output.area,
            telemetry);

    if (result !=
        shm_type_batch_result::success) {

        output = shm_runtime_v2{};
        return result;
    }

    const auto attached =
        attach_shm_runtime_v2_physical_columns(
            project,
            output);

    if (attached !=
        shm_runtime_v2_result::
            success) {

        output =
            shm_runtime_v2{};

        if (telemetry != nullptr) {
            *telemetry = {};
        }

        return attached;
    }

    return shm_runtime_v2_result::
        success;
}

shm_runtime_v2_result prepare_shm_runtime_v2(
    const compiled_project_view& project,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    shm_runtime_v2& output,
    shm_runtime_v2_prepare_telemetry* telemetry) noexcept {

    output = shm_runtime_v2{};

    const auto result =
        prepare_shm_type_batch_inline64(
            project,
            abi,
            layout,
            output.area,
            telemetry);

    if (result ==
            shm_type_batch_result::success &&
        telemetry != nullptr &&
        telemetry->inline_leaf_limit !=
            shm_runtime_v2_inline_leaf_limit) {

        output = shm_runtime_v2{};
        *telemetry = {};
        return shm_type_batch_result::
            invalid_input;
    }

    if (result !=
        shm_type_batch_result::success) {

        output = shm_runtime_v2{};
        return result;
    }

    try {
        shm_runtime_v2_link_builder builder{
            project,
            abi,
            layout,
            output,
        };

        const auto links =
            builder.build();

        if (links !=
            shm_runtime_v2_result::
                success) {

            output =
                shm_runtime_v2{};

            if (telemetry != nullptr) {
                *telemetry = {};
            }

            return links;
        }
    }
    catch (...) {
        output =
            shm_runtime_v2{};

        if (telemetry != nullptr) {
            *telemetry = {};
        }

        return shm_runtime_v2_result::
            failed;
    }

    return shm_runtime_v2_result::
        success;
}

shm_runtime_v2_result
materialize_shm_runtime_v2_canonical(
    const shm_runtime_v2& runtime,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> shm,
    shm_runtime_v2_execute_telemetry* telemetry) noexcept {

    return materialize_shm_type_batch_canonical(
        runtime.area,
        abi,
        layout,
        shm,
        telemetry);
}

shm_runtime_v2_result
mark_shm_runtime_v2_links(
    shm_runtime_v2& runtime,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> shm,
    shm_runtime_v2_link_telemetry* telemetry) noexcept {

    shm_runtime_v2_link_executor executor{
        runtime,
        abi,
        layout,
        shm,
        telemetry,
    };

    return executor.mark();
}

shm_runtime_v2_result
mark_shm_runtime_v2_persisted_direct_target_range(
    shm_runtime_v2& runtime,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> shm,
    shm_offset target_begin,
    shm_offset target_end,
    shm_runtime_v2_link_telemetry* telemetry) noexcept {

    shm_runtime_v2_link_executor executor{
        runtime,
        abi,
        layout,
        shm,
        telemetry,
    };

    return
        executor.
            mark_persisted_direct_target_range(
                target_begin,
                target_end);
}

shm_runtime_v2_result
mark_shm_runtime_v2_persisted_complex_targets(
    shm_runtime_v2& runtime,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> shm,
    shm_runtime_v2_link_telemetry* telemetry) noexcept {

    shm_runtime_v2_link_executor executor{
        runtime,
        abi,
        layout,
        shm,
        telemetry,
    };

    return
        executor.
            mark_persisted_complex_targets();
}

shm_runtime_v2_result
materialize_shm_runtime_v2_objects(
    const shm_runtime_v2& runtime,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> shm,
    shm_runtime_v2_execute_telemetry* telemetry) noexcept {

    return
        materialize_shm_type_batch_objects_object_major(
            runtime.area,
            abi,
            layout,
            shm,
            telemetry);
}

shm_runtime_v2_result
materialize_shm_runtime_v2_objects_range(
    const shm_runtime_v2& runtime,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> shm,
    std::size_t object_begin,
    std::size_t object_count,
    shm_runtime_v2_execute_telemetry* telemetry) noexcept {

    return
        materialize_shm_type_batch_objects_object_major_range(
            runtime.area,
            abi,
            layout,
            shm,
            object_begin,
            object_count,
            telemetry);
}

shm_runtime_v2_result
materialize_shm_runtime_v2_links(
    shm_runtime_v2& runtime,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> shm,
    shm_runtime_v2_link_telemetry* telemetry) noexcept {

    shm_runtime_v2_link_executor executor{
        runtime,
        abi,
        layout,
        shm,
        telemetry,
    };

    return executor.materialize();
}

shm_runtime_v2_result
materialize_shm_runtime_v2_initializations(
    shm_runtime_v2& runtime,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> shm,
    shm_runtime_v2_initialization_telemetry*
        telemetry) noexcept {

    shm_runtime_v2_link_executor executor{
        runtime,
        abi,
        layout,
        shm,
        nullptr,
        telemetry,
    };

    return
        executor.
            materialize_initializations();
}

}
