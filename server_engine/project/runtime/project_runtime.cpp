#ifdef CW_RUNTIME_OBJECT_LANES_AB
#include "object_lane_policy.hpp"
#define NOMINMAX
#include <Windows.h>
#endif
#include "project_runtime.hpp"

#include "runtime_binding.hpp"

#include "../abi/abi_layout.hpp"
#include "../persistence/project_artifact.hpp"
#include "../construction/execution_lanes.hpp"
#include "../shm/shm_layout.hpp"
#include "../shm/shm_runtime_v2.hpp"

#include "../../diagnostics/diagnostic_builder.hpp"
#include "../../diagnostics/diagnostic_descriptor.hpp"
#include "../../fixed_shared_memory.hpp"

#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../shm/runtime_plan_profile.hpp"
namespace cw::server {
namespace rpp01 = runtime_plan_profile01;

namespace {

[[nodiscard]] bool runtime_host_compatible(
    const server_abi_configuration& abi) noexcept {

    if (std::endian::native !=
            std::endian::little ||
        sizeof(bool) != 1 ||
        sizeof(char8_t) != 1 ||
        sizeof(char16_t) != 2 ||
        sizeof(char32_t) != 4 ||
        sizeof(short) != 2 ||
        sizeof(int) != 4 ||
        sizeof(long long) != 8 ||
        sizeof(float) != 4 ||
        sizeof(double) != 8) {

        return false;
    }

#if defined(_WIN32)
    return
        (abi.target ==
             abi_target::windows_x86 ||
         abi.target ==
             abi_target::windows_x64) &&
        sizeof(wchar_t) == 2 &&
        sizeof(long) == 4 &&
        sizeof(long double) == 8;
#else
    return
        abi.target ==
            abi_target::posix_x64 &&
        sizeof(void*) == 8 &&
        sizeof(wchar_t) == 4 &&
        sizeof(long) == 8 &&
        sizeof(long double) == 16;
#endif
}

[[nodiscard]] bool runtime_target_range_compatible(
    const server_abi_configuration& abi,
    std::uint64_t target_base_address,
    std::uint64_t runtime_size) noexcept {

    abi_properties properties;

    if (!abi_layout_properties(
            abi.target,
            properties) ||
        target_base_address == 0) {

        return false;
    }

    const auto mask =
        properties.reference_size == 4
        ? static_cast<std::uint64_t>(
            (std::numeric_limits<
                std::uint32_t>::max)())
        : (std::numeric_limits<
            std::uint64_t>::max)();

    if (target_base_address > mask) {
        return false;
    }

    std::uint64_t last_address =
        target_base_address;

    if (runtime_size != 0) {
        const auto tail =
            runtime_size - 1;

        if (tail >
            mask - target_base_address) {

            return false;
        }

        last_address += tail;
    }

    const auto reserved_begin =
        mask -
        static_cast<std::uint64_t>(
            link_handle::maximum_slot);

    return last_address <
        reserved_begin;
}

[[nodiscard]] bool has_reserved_system_object(
    const compiled_project_view& project) noexcept {

    const auto name =
        project.find_string(
            runtime_system_object_name);

    if (!name) {
        return false;
    }

    const auto root =
        project.identity_root();

    if (!root) {
        return true;
    }

    const auto identity =
        project.find_identity(
            root,
            name,
            identity_kind::object);

    return identity &&
        static_cast<bool>(
            project.find_object(
                identity));
}

[[nodiscard]] constexpr std::string_view
shm_layout_failure_detail(
    shm_layout_result result) noexcept {

    switch (result) {
    case shm_layout_result::success:
        return "SHM Runtime V2 layout prepared successfully";

    case shm_layout_result::invalid_input:
        return "compiled.bin cannot produce a valid SHM Runtime V2 layout";

    case shm_layout_result::unsupported_type:
        return "SHM Runtime V2 layout contains an unsupported native type";

    case shm_layout_result::overflow:
        return "SHM Runtime V2 layout size or alignment overflowed";

    case shm_layout_result::failed:
        return "SHM Runtime V2 layout workspace allocation failed";
    }

    return "SHM Runtime V2 layout preparation failed";
}

[[nodiscard]] constexpr std::string_view
runtime_v2_failure_detail(
    shm_runtime_v2_result result) noexcept {

    switch (result) {
    case shm_runtime_v2_result::success:
        return "SHM Runtime V2 materialized successfully";

    case shm_runtime_v2_result::invalid_input:
        return "Compiled Runtime V2 construction data is not materializable";

    case shm_runtime_v2_result::conflicting_link_target:
        return "Multiple static links bind the same physical reference field through different aliases";

    case shm_runtime_v2_result::unsupported_type:
        return "Runtime V2 contains a type not supported by FIXED_DIRECT materialization";

    case shm_runtime_v2_result::incompatible_abi:
        return "Server process/compiler representation cannot encode configured Runtime V2 ABI";

    case shm_runtime_v2_result::overflow:
        return "Runtime V2 preparation or materialization overflowed";

    case shm_runtime_v2_result::failed:
        return "Runtime V2 physical metadata allocation failed";
    }

    return "SHM Runtime V2 operation failed";
}

[[nodiscard]] std::string runtime_v2_failure_detail(
    shm_runtime_v2_result result, std::string_view phase) {
    std::string detail{phase};
    detail += ": ";
    detail += runtime_v2_failure_detail(result);
    return detail;
}

[[nodiscard]] constexpr std::string_view
shared_memory_failure_detail(
    fixed_shared_memory_result result) noexcept {

    switch (result) {
    case fixed_shared_memory_result::success:
        return "Project SHM created successfully";

    case fixed_shared_memory_result::invalid_argument:
        return "Project SHM request violates the exact-address mapping contract";

    case fixed_shared_memory_result::already_exists:
        return "Configured Project SHM name already exists";

    case fixed_shared_memory_result::not_found:
        return "Project SHM creation unexpectedly reported not_found";

    case fixed_shared_memory_result::address_unavailable:
        return "Configured Project SHM virtual address is unavailable";

    case fixed_shared_memory_result::size_mismatch:
        return "Project SHM creation reported an unexpected size mismatch";

    case fixed_shared_memory_result::failed:
        return "Project SHM operating-system creation failed";
    }

    return "Project SHM creation failed";
}

void add_runtime_link_mark_telemetry(
    shm_runtime_v2_link_telemetry& target,
    const shm_runtime_v2_link_telemetry& source) noexcept {

    target.targets_marked +=
        source.targets_marked;
    target.dereference_reads +=
        source.dereference_reads;
}

struct runtime_link_mark_job final {
    shm_runtime_v2* runtime = nullptr;
    const server_abi_configuration* abi = nullptr;
    const shm_layout* layout = nullptr;
    std::span<std::byte> shm;
    shm_offset layout_size = 0;
    std::size_t active_lanes = 1;
    std::span<shm_runtime_v2_result> results;
    std::span<shm_runtime_v2_link_telemetry> telemetry;
};

void runtime_link_mark_lane(
    void* value,
    std::size_t lane) noexcept {

    auto& job =
        *static_cast<runtime_link_mark_job*>(
            value);

    if (lane >=
            job.active_lanes ||
        job.active_lanes == 0) {

        return;
    }

    const auto base =
        job.layout_size /
        static_cast<shm_offset>(
            job.active_lanes);

    const auto remainder =
        job.layout_size %
        static_cast<shm_offset>(
            job.active_lanes);

    const auto lane_value =
        static_cast<shm_offset>(
            lane);

    const auto preceding_extra =
        lane_value < remainder
        ? lane_value
        : remainder;

    const auto begin =
        lane_value *
            base +
        preceding_extra;

    const auto count =
        base +
        static_cast<shm_offset>(
            lane_value < remainder);

    job.results[lane] =
        mark_shm_runtime_v2_persisted_direct_target_range(
            *job.runtime,
            *job.abi,
            *job.layout,
            job.shm,
            begin,
            begin + count,
            &job.telemetry[lane]);
}

[[nodiscard]] shm_runtime_v2_result
runtime_mark_links_parallel(
    shm_runtime_v2& runtime,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> shm,
    shm_runtime_v2_link_telemetry* telemetry,
    std::size_t& lanes_used) noexcept {

    lanes_used = 1;

    if (telemetry != nullptr) {
        *telemetry = {};
    }

    if (!runtime.persisted_physical() ||
        runtime.link_count() == 0 ||
        layout.size() == 0) {

        return mark_shm_runtime_v2_links(
            runtime,
            abi,
            layout,
            shm,
            telemetry);
    }

    const auto capacity =
        execution_lane_capacity();

    const auto active_lanes =
        runtime.link_count() <
            capacity
        ? runtime.link_count()
        : capacity;

    if (active_lanes <= 1) {
        return mark_shm_runtime_v2_links(
            runtime,
            abi,
            layout,
            shm,
            telemetry);
    }

    try {
        std::vector<shm_runtime_v2_result>
            results(
                active_lanes,
                shm_runtime_v2_result::success);

        std::vector<shm_runtime_v2_link_telemetry>
            lane_telemetry(
                active_lanes);

        execution_lanes lanes;

        if (!succeeded(
                lanes.start(
                    active_lanes))) {

            return mark_shm_runtime_v2_links(
                runtime,
                abi,
                layout,
                shm,
                telemetry);
        }

        runtime_link_mark_job job{
            &runtime,
            &abi,
            &layout,
            shm,
            layout.size(),
            active_lanes,
            results,
            lane_telemetry,
        };

        if (!succeeded(
                lanes.run(
                    active_lanes,
                    runtime_link_mark_lane,
                    &job))) {

            return shm_runtime_v2_result::
                failed;
        }

        for (const auto result :
             results) {

            if (result !=
                shm_runtime_v2_result::success) {

                return result;
            }
        }

        shm_runtime_v2_link_telemetry
            combined{};

        for (const auto& value :
             lane_telemetry) {

            add_runtime_link_mark_telemetry(
                combined,
                value);
        }

        combined.links_prepared =
            runtime.link_count();

        combined.endpoint_programs =
            runtime.link_endpoint_program_count();

        combined.dereference_steps =
            runtime.link_dereference_count();

        if (telemetry != nullptr) {
            *telemetry =
                combined;
        }

        lanes_used =
            active_lanes;

        return shm_runtime_v2_result::
            success;
    }
    catch (...) {
        return shm_runtime_v2_result::
            failed;
    }
}

void add_runtime_object_telemetry(
    shm_runtime_v2_execute_telemetry& target,
    const shm_runtime_v2_execute_telemetry& source) noexcept {

    target.api_applications += source.api_applications;
    target.canonical_roots += source.canonical_roots;
    target.objects += source.objects;
    target.reference_writes += source.reference_writes;
    target.relative_reference_writes +=
        source.relative_reference_writes;
    target.absolute_reference_writes +=
        source.absolute_reference_writes;
    target.object_reference_writes +=
        source.object_reference_writes;
    target.store_writes += source.store_writes;
    target.constructor_default_writes +=
        source.constructor_default_writes;
    target.pending_link_preserves +=
        source.pending_link_preserves;
    target.batch_api_applications +=
        source.batch_api_applications;
    target.child_visits += source.child_visits;
    target.repeat_visits += source.repeat_visits;
    target.repeat_iterations += source.repeat_iterations;
    target.object_batches += source.object_batches;
    target.canonical_batches += source.canonical_batches;
    target.object_patch_writes +=
        source.object_patch_writes;
}

struct runtime_object_job final {
    const shm_runtime_v2* runtime = nullptr;
    const server_abi_configuration* abi = nullptr;
    const shm_layout* layout = nullptr;
    std::span<std::byte> shm;
    std::size_t object_count = 0;
    std::size_t active_lanes = 1;
    std::span<shm_runtime_v2_result> results;
    std::span<shm_runtime_v2_execute_telemetry> telemetry;
};

#ifdef CW_RUNTIME_OBJECT_LANES_AB
struct pretouch_job {
    volatile std::byte* bytes;
    std::size_t begin, pages, page_size, lanes;
};
void pretouch_lane(void* context, std::size_t lane) noexcept {
    auto& job = *static_cast<pretouch_job*>(context);
    const auto first = job.pages / job.lanes * lane + (std::min)(lane, job.pages % job.lanes);
    const auto count = job.pages / job.lanes + (lane < job.pages % job.lanes);
    for (std::size_t i = first; i < first + count; ++i) {
        const auto offset = job.begin + i * job.page_size;
        const auto value = job.bytes[offset];
        job.bytes[offset] = value;
    }
}
#endif

void runtime_object_lane(
    void* value,
    std::size_t lane) noexcept {

    auto& job =
        *static_cast<runtime_object_job*>(
            value);

    if (lane >=
            job.active_lanes ||
        job.active_lanes == 0) {

        return;
    }

    const auto base =
        job.object_count /
        job.active_lanes;

    const auto remainder =
        job.object_count %
        job.active_lanes;

    const auto preceding_extra =
        lane < remainder
        ? lane
        : remainder;

    const auto begin =
        lane *
            base +
        preceding_extra;

    const auto count =
        base +
        static_cast<std::size_t>(
            lane < remainder);

    auto* const lane_telemetry =
        job.telemetry.empty()
        ? nullptr
        : &job.telemetry[lane];

    job.results[lane] =
        materialize_shm_runtime_v2_objects_range(
            *job.runtime,
            *job.abi,
            *job.layout,
            job.shm,
            begin,
            count,
            lane_telemetry);
}

[[nodiscard]] shm_runtime_v2_result
runtime_materialize_objects_parallel(
    const shm_runtime_v2& runtime,
    const server_abi_configuration& abi,
    const shm_layout& layout,
    std::span<std::byte> shm,
    shm_runtime_v2_execute_telemetry* telemetry,
    std::size_t& lanes_used) noexcept {

#ifdef CW_RUNTIME_OBJECT_LANES_AB
    struct object_phase_probe {
        std::size_t& used;
        std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        ~object_phase_probe() {
            detail::last_object_lanes = used;
            detail::last_object_phase_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - started).count());
        }
    } probe{lanes_used};
#endif
    lanes_used = 1;

    if (telemetry != nullptr) {
        *telemetry = {};
    }

    const auto object_count =
        runtime.object_count();

    auto capacity = execution_lane_capacity();
#ifdef CW_RUNTIME_OBJECT_LANES_AB
    if (detail::object_lane_cap != 0)
        capacity = (std::min)(capacity, detail::object_lane_cap);
#endif

    const auto active_lanes =
        object_count <
            capacity
        ? object_count
        : capacity;

    if (active_lanes <= 1) {
        return materialize_shm_runtime_v2_objects(
            runtime,
            abi,
            layout,
            shm,
            telemetry);
    }

    try {
        std::vector<shm_runtime_v2_result>
            results(
                active_lanes,
                shm_runtime_v2_result::success);

        std::vector<shm_runtime_v2_execute_telemetry>
            lane_telemetry;

        if (telemetry != nullptr) {
            lane_telemetry.resize(
                active_lanes);
        }

        execution_lanes lanes;

        if (!succeeded(
                lanes.start(
                    active_lanes))) {

            return materialize_shm_runtime_v2_objects(
                runtime,
                abi,
                layout,
                shm,
                telemetry);
        }

        runtime_object_job job{
            &runtime,
            &abi,
            &layout,
            shm,
            object_count,
            active_lanes,
            results,
            lane_telemetry,
        };

        if (!succeeded(
                lanes.run(
                    active_lanes,
                    runtime_object_lane,
                    &job))) {

            if (telemetry != nullptr) {
                *telemetry = {};
            }

            return materialize_shm_runtime_v2_objects(
                runtime,
                abi,
                layout,
                shm,
                telemetry);
        }

        for (const auto result :
             results) {

            if (result !=
                shm_runtime_v2_result::success) {

                return result;
            }
        }

        if (telemetry != nullptr) {
            for (const auto& value :
                 lane_telemetry) {

                add_runtime_object_telemetry(
                    *telemetry,
                    value);
            }
        }

        lanes_used =
            active_lanes;

        return shm_runtime_v2_result::
            success;
    }
    catch (...) {
        if (telemetry != nullptr) {
            *telemetry = {};
        }

        return materialize_shm_runtime_v2_objects(
            runtime,
            abi,
            layout,
            shm,
            telemetry);
    }
}

[[nodiscard]] bool runtime_mapping_size(
    std::uint64_t runtime_size,
    std::size_t page_size,
    std::size_t& output) noexcept {

    output = 0;

    if (page_size == 0) {
        return false;
    }

    const auto page =
        static_cast<std::uint64_t>(
            page_size);

    std::uint64_t value =
        runtime_size == 0
        ? page
        : runtime_size;

    const auto remainder =
        value % page;

    if (remainder != 0) {
        const auto padding =
            page - remainder;

        if (value >
            (std::numeric_limits<std::uint64_t>::max)() -
                padding) {

            return false;
        }

        value += padding;
    }

    if (value >
        static_cast<std::uint64_t>(
            (std::numeric_limits<std::size_t>::max)())) {

        return false;
    }

    output =
        static_cast<std::size_t>(
            value);

    return output != 0;
}

}

server_status create_resident_project(
    const std::filesystem::path& project_path,
    const server_settings_configuration& settings,
    operation_id operation,
    diagnostic_collection& diagnostics,
    read_only_file_mapping&& compiled_mapping,
    compiled_project_view compiled,
    std::unique_ptr<project>& output,
    project_runtime_telemetry* telemetry) {

    project_artifact_layout layout;

    if (make_project_artifact_layout(
            project_path,
            settings.files,
            layout) !=
        project_artifact_layout_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_invalid_configuration,
                operation)
                .file(project_path)
                .detail(
                    "Cannot construct Project artifact layout for runtime.bin")
                .build());

        return server_status::io_error;
    }

    read_only_file_mapping runtime_mapping;

    const auto opened =
        runtime_mapping.open(
            layout.runtime);

    if (opened !=
        read_only_file_mapping_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(layout.runtime)
                .detail(
                    opened ==
                            read_only_file_mapping_result::not_found
                        ? "Resident publication requires existing runtime.bin"
                        : "Cannot memory-map runtime.bin")
                .build());

        return opened ==
                read_only_file_mapping_result::failed
            ? server_status::io_error
            : server_status::project_artifact_invalid;
    }

    runtime_project_view runtime_project;

    if (runtime_project.bind(
            runtime_mapping.bytes()) !=
        runtime_project_image_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(layout.runtime)
                .detail(
                    "runtime.bin failed structural binding")
                .build());

        return server_status::project_artifact_invalid;
    }

    return create_resident_project(
        project_path,
        settings,
        operation,
        diagnostics,
        std::move(compiled_mapping),
        compiled,
        std::move(runtime_mapping),
        runtime_project,
        output,
        telemetry);
}

server_status create_resident_project(
    const std::filesystem::path& project_path,
    const server_settings_configuration& settings,
    operation_id operation,
    diagnostic_collection& diagnostics,
    read_only_file_mapping&& compiled_mapping,
    compiled_project_view compiled,
    read_only_file_mapping&& runtime_mapping,
    runtime_project_view runtime_project,
    std::unique_ptr<project>& output,
    project_runtime_telemetry* telemetry) {

    output.reset();

    // Validate the generation before any runtime columns/SHM are consumed.
    if (!artifact_generation::matches(compiled.publish_generation(),runtime_project.publish_generation())) {
        diagnostics.emit(diagnostic(diagnostics::project_runtime_failed,operation)
            .file(project_path).detail("compiled.bin/runtime.bin missing or mismatched PublishID; PUBLISH required").build());
        return server_status::project_artifact_invalid;
    }
    // Construction spans point into runtime_mapping; the mapping is
    // intentionally transient and dies after resident bindings are copied.
    (void)runtime_mapping;

    if (telemetry != nullptr) {
        *telemetry = {};
    }

    using clock_type =
        std::chrono::steady_clock;

    const auto elapsed_ns =
        [](clock_type::time_point begin,
           clock_type::time_point end) noexcept {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<
                    std::chrono::nanoseconds>(
                        end - begin)
                    .count());
        };

    if (settings.shm.mode !=
        shm_runtime_mode::fixed_direct) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_unsupported,
                operation)
                .file(project_path)
                .detail(
                    "Configured SHM Runtime mode is not implemented")
                .build());

        return server_status::unsupported;
    }

    if (!runtime_host_compatible(
            settings.abi)) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_unsupported,
                operation)
                .file(project_path)
                .detail(
                    "Server process/compiler representation cannot encode the configured FIXED_DIRECT target ABI")
                .build());

        return server_status::unsupported;
    }

    if (has_reserved_system_object(
            compiled)) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    "Root Runtime object name 'System' is reserved by Server Runtime")
                .build());

        return server_status::project_runtime_failed;
    }

    // RUNTIME-V2-INITIALIZATIONS-04:
    // Constructor defaults, static Graph links and Source scalar
    // initializations are all physical Runtime V2 construction phases.
    const auto constructor_defaults =
        compiled.constructor_default_count();

    const auto link_count =
        compiled.live_link_count();

    const auto initialization_count =
        compiled.initialization_count();

    if (telemetry != nullptr) {
        telemetry->runtime_v2 = true;

        telemetry->
            runtime_v2_constructor_defaults =
                constructor_defaults;

        telemetry->runtime_v2_link_count =
            link_count;

        telemetry->
            runtime_v2_initialization_count =
                initialization_count;
    }

    shm_layout v2_layout;
    shm_runtime_v2 v2_runtime;

    std::uint64_t runtime_size = 0;

    const auto layout_started =
        clock_type::now();

    rpp01::measured("resident_layout", [&]() { return attach_shm_layout_columns(
        runtime_project,
        v2_layout); });

    const auto layout_finished =
        clock_type::now();

    if (telemetry != nullptr) {
        telemetry->layout_ns =
            elapsed_ns(
                layout_started,
                layout_finished);

        telemetry->runtime_v2_persisted_layout =
            true;
    }

    runtime_size =
        v2_layout.size();

    const auto prepare_started =
        clock_type::now();

    const auto prepared_runtime =
        rpp01::measured("resident_prepare", [&]() { return prepare_shm_runtime_v2_persisted(
            runtime_project,
            settings.abi,
            v2_layout,
            v2_runtime,
            telemetry != nullptr
                ? &telemetry->
                    runtime_v2_prepare
                : nullptr); });

    const auto prepare_finished =
        clock_type::now();

    if (telemetry != nullptr) {
        telemetry->runtime_v2_prepare_ns =
            elapsed_ns(
                prepare_started,
                prepare_finished);

        telemetry->runtime_v2_persisted_execution =
            v2_runtime.persisted_physical();

        telemetry->runtime_v2_metadata_bytes =
            static_cast<std::uint64_t>(
                v2_runtime.construction_bytes());

        telemetry->
            runtime_v2_link_dereferences =
                static_cast<std::uint64_t>(
                    v2_runtime.
                        link_dereference_count());

        telemetry->runtime_v2_links.links_prepared =
            static_cast<std::uint64_t>(
                v2_runtime.link_count());

        telemetry->runtime_v2_links.endpoint_programs =
            static_cast<std::uint64_t>(
                v2_runtime.
                    link_endpoint_program_count());

        telemetry->runtime_v2_links.dereference_steps =
            static_cast<std::uint64_t>(
                v2_runtime.
                    link_dereference_count());

        telemetry->
            runtime_v2_initialization_dereferences =
                static_cast<std::uint64_t>(
                    v2_runtime.
                        initialization_dereference_count());

        telemetry->
            runtime_v2_initializations.
                initializations_prepared =
            static_cast<std::uint64_t>(
                v2_runtime.
                    initialization_count());

        telemetry->
            runtime_v2_initializations.
                endpoint_programs =
            static_cast<std::uint64_t>(
                v2_runtime.
                    initialization_count());

        telemetry->
            runtime_v2_initializations.
                dereference_steps =
            static_cast<std::uint64_t>(
                v2_runtime.
                    initialization_dereference_count());
    }

    if (prepared_runtime !=
        shm_runtime_v2_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    runtime_v2_failure_detail(
                        prepared_runtime, "persisted runtime preparation"))
                .build());

        return prepared_runtime ==
                    shm_runtime_v2_result::
                        unsupported_type ||
                prepared_runtime ==
                    shm_runtime_v2_result::
                        incompatible_abi
            ? server_status::unsupported
            : server_status::
                project_runtime_failed;
    }

    if (telemetry != nullptr) {
        telemetry->runtime_bytes =
            runtime_size;
    }

    if (!runtime_target_range_compatible(
            settings.abi,
            settings.shm.fixed_base_address,
            runtime_size)) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    "Configured Project SHM address range is not representable by the FIXED_DIRECT target ABI")
                .build());

        return server_status::project_runtime_failed;
    }

    std::size_t mapping_size = 0;

    if (!runtime_mapping_size(
            runtime_size,
            fixed_shared_memory::
                size_alignment(),
            mapping_size)) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    "Runtime size cannot be represented as an OS-aligned Project SHM mapping")
                .build());

        return server_status::project_runtime_failed;
    }

    if (settings.shm.fixed_base_address >
        static_cast<std::uint64_t>(
            (std::numeric_limits<std::uintptr_t>::max)())) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    "Configured Project SHM virtual address is not representable by this process")
                .build());

        return server_status::project_runtime_failed;
    }

    if (telemetry != nullptr) {
        telemetry->shm_bytes =
            static_cast<std::uint64_t>(
                mapping_size);
    }

    fixed_shared_memory shared_memory;

    const auto shm_create_started =
        clock_type::now();

    const auto created =
        rpp01::measured("resident_shm_create", [&]() { return shared_memory.create(
            settings.shm.name,
            mapping_size,
            static_cast<std::uintptr_t>(
                settings.shm.fixed_base_address)); });

    const auto shm_create_finished =
        clock_type::now();

    if (telemetry != nullptr) {
        telemetry->shm_create_ns =
            elapsed_ns(
                shm_create_started,
                shm_create_finished);
    }

    if (created !=
        fixed_shared_memory_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    shared_memory_failure_detail(
                        created))
                .build());

        return server_status::project_runtime_failed;
    }

    // RUNTIME-SHM-PARALLEL-OBJECTS-NO-PRETOUCH-09C-02B:
    // A new FIXED_DIRECT mapping is logically zero. Do not establish every
    // page in a separate pass; the 24-lane Object phase below now performs
    // first-touch while executing the real construction program.
    //
    // canonical + link marking still precede Objects unchanged so this remains
    // a single-variable A/B against 09C-02A. Pretouch telemetry stays zero.

    const auto materialization_started =
        clock_type::now();

    const auto canonical_started =
        clock_type::now();

    const auto canonical =
        rpp01::measured("resident_canonical", [&]() { return materialize_shm_runtime_v2_canonical(
            v2_runtime,
            settings.abi,
            v2_layout,
            shared_memory.bytes(),
            telemetry != nullptr
                ? &telemetry->
                    runtime_v2_canonical
                : nullptr); });

    const auto canonical_finished =
        clock_type::now();

    if (telemetry != nullptr) {
        telemetry->phases.canonical_ns =
            elapsed_ns(
                canonical_started,
                canonical_finished);
    }

    if (canonical !=
        shm_runtime_v2_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    runtime_v2_failure_detail(
                        canonical, "canonical materialization"))
                .build());

        return canonical ==
                    shm_runtime_v2_result::
                        unsupported_type ||
                canonical ==
                    shm_runtime_v2_result::
                        incompatible_abi
            ? server_status::unsupported
            : server_status::
                project_runtime_failed;
    }

    const auto links_mark_started =
        clock_type::now();

    std::size_t link_mark_lanes = 1;

    const auto links_marked =
        rpp01::measured("resident_mark_links", [&]() { return runtime_mark_links_parallel(
            v2_runtime,
            settings.abi,
            v2_layout,
            shared_memory.bytes(),
            telemetry != nullptr
                ? &telemetry->
                    runtime_v2_links
                : nullptr,
            link_mark_lanes); });

    const auto links_mark_finished =
        clock_type::now();

    if (telemetry != nullptr) {
        telemetry->phases.links_mark_ns =
            elapsed_ns(
                links_mark_started,
                links_mark_finished);

        telemetry->runtime_v2_link_mark_lanes =
            link_mark_lanes;
    }

    if (links_marked !=
        shm_runtime_v2_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    runtime_v2_failure_detail(
                        links_marked, "link target marking"))
                .build());

        return links_marked ==
                    shm_runtime_v2_result::
                        unsupported_type ||
                links_marked ==
                    shm_runtime_v2_result::
                        incompatible_abi
            ? server_status::unsupported
            : server_status::
                project_runtime_failed;
    }

    const auto objects_started =
        clock_type::now();

    std::size_t object_lanes = 1;

#ifdef CW_RUNTIME_OBJECT_LANES_AB
    detail::last_pretouch_ns = 0;
    detail::last_pretouch_bytes = 0;
    if (detail::object_pretouch) {
        const auto started = clock_type::now();
        auto begin = v2_layout.size();
        for (std::size_t i = 0; i < compiled.object_slot_count(); ++i) {
            const auto object = compiled.object_at(i);
            shm_offset offset = 0;
            if (object && v2_layout.object_offset(object, offset)) begin = (std::min)(begin, offset);
        }
        const auto end = v2_layout.size();
        if (begin < end && end <= shared_memory.bytes().size()) {
            SYSTEM_INFO info{};
            GetSystemInfo(&info);
            const auto page = static_cast<std::size_t>(info.dwPageSize);
            // The mapping base is page aligned. Touch only bytes in the Object tail.
            const auto first = static_cast<std::size_t>(begin);
            auto* bytes = static_cast<volatile std::byte*>(shared_memory.bytes().data());
            const auto value = bytes[first];
            bytes[first] = value;
            const auto aligned = first + (page - first % page);
            const auto pages = aligned < end ? (static_cast<std::size_t>(end) - aligned + page - 1) / page : 0;
            execution_lanes lanes;
            const auto count = execution_lane_capacity();
            pretouch_job job{bytes, aligned, pages, page, count};
            if (!succeeded(lanes.start(count)) || !succeeded(lanes.run(count, pretouch_lane, &job))) {
                job.lanes = 1;
                pretouch_lane(&job, 0);
            }
            detail::last_pretouch_bytes = static_cast<std::size_t>(end - begin);
        }
        detail::last_pretouch_ns = elapsed_ns(started, clock_type::now());
    }
#endif

    const auto objects =
        rpp01::measured("resident_objects", [&]() { return runtime_materialize_objects_parallel(
            v2_runtime,
            settings.abi,
            v2_layout,
            shared_memory.bytes(),
            telemetry != nullptr
                ? &telemetry->
                    runtime_v2_objects
                : nullptr,
            object_lanes); });

    const auto objects_finished =
        clock_type::now();

    if (telemetry != nullptr) {
        telemetry->phases.objects_ns =
            elapsed_ns(
                objects_started,
                objects_finished);

        telemetry->runtime_v2_object_lanes =
            object_lanes;
    }

    if (objects !=
        shm_runtime_v2_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    runtime_v2_failure_detail(
                        objects, "object materialization"))
                .build());

        return objects ==
                    shm_runtime_v2_result::
                        unsupported_type ||
                objects ==
                    shm_runtime_v2_result::
                        incompatible_abi
            ? server_status::unsupported
            : server_status::
                project_runtime_failed;
    }

    const auto links_started =
        clock_type::now();

    const auto links =
        rpp01::measured("resident_links", [&]() { return materialize_shm_runtime_v2_links(
            v2_runtime,
            settings.abi,
            v2_layout,
            shared_memory.bytes(),
            telemetry != nullptr
                ? &telemetry->
                    runtime_v2_links
                : nullptr); });

    const auto links_finished =
        clock_type::now();

    if (telemetry != nullptr) {
        telemetry->
            phases.
                links_materialize_ns =
            elapsed_ns(
                links_started,
                links_finished);
    }

    if (links !=
        shm_runtime_v2_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    runtime_v2_failure_detail(
                        links, "link resolution"))
                .build());

        return links ==
                    shm_runtime_v2_result::
                        unsupported_type ||
                links ==
                    shm_runtime_v2_result::
                        incompatible_abi
            ? server_status::unsupported
            : server_status::
                project_runtime_failed;
    }

    const auto initializations_started =
        clock_type::now();

    const auto initializations =
        rpp01::measured("resident_initializations", [&]() { return materialize_shm_runtime_v2_initializations(
            v2_runtime,
            settings.abi,
            v2_layout,
            shared_memory.bytes(),
            telemetry != nullptr
                ? &telemetry->
                    runtime_v2_initializations
                : nullptr); });

    const auto initializations_finished =
        clock_type::now();

    if (telemetry != nullptr) {
        telemetry->
            phases.
                initializations_ns =
            elapsed_ns(
                initializations_started,
                initializations_finished);
    }

    if (initializations !=
        shm_runtime_v2_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    runtime_v2_failure_detail(
                        initializations, "initialization application"))
                .build());

        return initializations ==
                    shm_runtime_v2_result::
                        unsupported_type ||
                initializations ==
                    shm_runtime_v2_result::
                        incompatible_abi
            ? server_status::unsupported
            : server_status::
                project_runtime_failed;
    }

    const auto materialization_finished =
        clock_type::now();

    if (telemetry != nullptr) {
        telemetry->materialization_ns =
            elapsed_ns(
                materialization_started,
                materialization_finished);
    }

    runtime_binding_index bindings;

    const auto bindings_ready =
        rpp01::measured("resident_bindings", [&]() { return prepare_runtime_bindings(
            compiled,
            v2_layout,
            settings.abi,
            settings.shm.fixed_base_address,
            bindings); });

    if (!bindings_ready) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    "Cannot publish Runtime binding index")
                .build());

        return server_status::project_runtime_failed;
    }

    // Construction-only V2 metadata must not overlap the resident Project
    // lifetime. runtime_size and runtime_binding_index are already detached
    // from shm_layout / shm_runtime_v2 at this point.
    v2_runtime = shm_runtime_v2{};
    v2_layout = shm_layout{};

    try {
        output =
            rpp01::measured("resident_project", [&]() { return std::make_unique<project>(
                project_path,
                std::move(compiled_mapping),
                compiled,
                std::move(shared_memory),
                std::move(bindings),
                runtime_size); });
    }
    catch (...) {
        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(project_path)
                .detail(
                    "Cannot allocate resident Project state after Runtime/SHM creation")
                .build());

        return server_status::project_runtime_failed;
    }

    return server_status::success;
}

}
