#ifdef CW_CONSTRUCTION_EARLY_RELEASE_AB
#include "construction/early_release_policy.hpp"
#include <optional>
#endif
#include "project_full_construction.hpp"
#ifdef CW_CANONICALIZER_TRACE
#include "../../experiments/canonicalizer-01/capture.hpp"
#endif

#include "project_lifecycle_context.hpp"
#include "project_configuration_manifest_store.hpp"
#include "runtime/project_runtime.hpp"
#include "shm/shm_layout.hpp"
#include "shm/shm_type_batch.hpp"
#include "shm/shm_runtime_v2.hpp"
#include "assign/assign_input.hpp"
#include "construction/execution_lanes.hpp"
#include "frontend/source_discovery.hpp"
#include "parser/parser.hpp"
#include "persistence/compiled_project.hpp"
#include "persistence/crc64_ecma.hpp"
#include "persistence/runtime_project.hpp"
#include "persistence/database.hpp"
#include "persistence/project_artifact.hpp"
#include "persistence/source_save.hpp"

#include "../diagnostics/diagnostic_builder.hpp"
#include "../read_only_file_mapping.hpp"
#include "../writable_file_mapping.hpp"
#include "../diagnostics/diagnostic_descriptor.hpp"

#include <array>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "shm/runtime_plan_profile.hpp"
namespace cw::server {
namespace rpp01 = runtime_plan_profile01;
namespace {

[[nodiscard]] server_status emit_source_failure(
    file_context& files,
    file_id file,
    source_range range,
    const diagnostic_descriptor& descriptor,
    std::string_view detail,
    operation_id operation,
    diagnostic_collection& diagnostics,
    diagnostic_file_id* cached_source = nullptr) {

    if (!file ||
        !files.contains(file)) {

        return server_status::success;
    }

    try {
        const auto path_view =
            files.path(file);

        const std::filesystem::path path{
            path_view.begin(),
            path_view.end()};

        if (!files.content_available(file)) {
            diagnostics.emit(
                diagnostic(descriptor, operation).file(path).detail(detail).build());
            return server_status::success;
        }

        const auto source =
            files.content(file);

        auto diagnostic_file = cached_source ? *cached_source : invalid_diagnostic_file_id;
        if (diagnostic_file == invalid_diagnostic_file_id) {
            diagnostic_file = diagnostics.add_source(path, std::string{source.data(), source.size()});
            if (cached_source) *cached_source = diagnostic_file;
        }

        const auto location =
            diagnostics.locate(
                diagnostic_file,
                range.offset,
                range.length);

        diagnostics.emit(
            diagnostic(
                descriptor,
                operation)
                .location(location)
                .detail(detail)
                .build());

        return server_status::success;
    }
    catch (...) {
        return server_status::io_error;
    }
}

[[nodiscard]] server_status emit_parser_warnings(
    file_context& files,
    const std::vector<parser_warning>& warnings,
    operation_id operation,
    diagnostic_collection& diagnostics, bool reuse_sources) {
    std::vector<diagnostic_file_id> source_ids;
    if (reuse_sources) {
        try { source_ids.assign(files.size() + 1, invalid_diagnostic_file_id); }
        catch (...) { return server_status::io_error; }
    }

    for (const auto& warning :
         warnings) {

        const diagnostic_descriptor* descriptor =
            nullptr;

        switch (warning.kind) {
        case parser_warning_kind::duplicate_alias:
            descriptor = &diagnostics::project_duplicate_alias;
            break;
        case parser_warning_kind::
                duplicate_initialization:
            descriptor =
                &diagnostics::
                    project_duplicate_initialization;
            break;
        }

        if (descriptor == nullptr) {
            return server_status::
                project_configuration_invalid;
        }

        const auto emitted =
            emit_source_failure(
                files,
                warning.file,
                warning.source,
                *descriptor,
                warning.detail,
                operation,
                diagnostics,
                reuse_sources && warning.file.value() < source_ids.size()
                    ? &source_ids[warning.file.value()] : nullptr);

        if (!succeeded(emitted)) {
            return emitted;
        }
    }

    return server_status::success;
}


enum class full_persistence_status : std::uint8_t {
    pending,
    success,
    io_failed,
    invalid,
};

enum class full_persistence_stage : std::uint8_t {
    none,
    prepare,
    create,
    encode,
    validate,
    flush,
    dispatch,
};

struct full_persistence_result final {
    full_persistence_status status =
        full_persistence_status::pending;

    full_persistence_stage stage =
        full_persistence_stage::none;
};

enum class full_persistence_artifact : std::size_t {
    compiled,
    source,
    database,
    manifest,
    count,
};

inline constexpr std::size_t
    full_persistence_artifact_count =
        static_cast<std::size_t>(
            full_persistence_artifact::count);

[[nodiscard]] constexpr full_persistence_result
persistence_success() noexcept {

    return {
        full_persistence_status::success,
        full_persistence_stage::none,
    };
}

[[nodiscard]] constexpr full_persistence_result
persistence_io_failure(
    full_persistence_stage stage) noexcept {

    return {
        full_persistence_status::io_failed,
        stage,
    };
}

[[nodiscard]] constexpr full_persistence_result
persistence_invalid(
    full_persistence_stage stage) noexcept {

    return {
        full_persistence_status::invalid,
        stage,
    };
}

struct physical_plan_job final {
    const compiled_project_view& compiled;
    const server_abi_configuration& abi;
    const shm_layout& layout;
    shm_type_batch& type;
    shm_runtime_v2& runtime;
    full_construction_telemetry* telemetry;
    shm_runtime_v2_physical_plan_telemetry
        runtime_plan_telemetry{};
    std::size_t active_lanes = 1;
    shm_type_batch_result type_result = shm_type_batch_result::invalid_input;
    shm_runtime_v2_result runtime_result = shm_runtime_v2_result::invalid_input;
    bool stage_publish_links = false;
    writable_file_mapping* flush_mapping = nullptr;
    writable_file_mapping_result flush_result = writable_file_mapping_result::failed;

    static void run(void* context, std::size_t lane) noexcept {
        auto& job = *static_cast<physical_plan_job*>(context);
        using clock_type = std::chrono::steady_clock;
        const auto tasks = job.flush_mapping != nullptr ? std::size_t{3} : std::size_t{2};
        for (auto task = lane; task < tasks; task += job.active_lanes) {
            rpp01::scope profile_task(task == 0 ? "outer_type" : task == 1 ? "outer_runtime" : "outer_flush");
            const auto started = job.telemetry != nullptr
                ? clock_type::now() : clock_type::time_point{};
            if (task == 0) {
                job.type_result = prepare_shm_type_batch_inline64(
                    job.compiled, job.abi, job.layout, job.type);
            }
            else if (task == 1) {
                job.runtime_result = prepare_shm_runtime_v2_physical_plan(
                    job.compiled,
                    job.abi,
                    job.layout,
                    job.runtime,
                    job.telemetry != nullptr
                        ? &job.runtime_plan_telemetry
                        : nullptr,
                    job.stage_publish_links);
            }
            else {
                // Encoding is complete. The other lanes only read this image;
                // its durable flush can overlap their physical-plan work.
                job.flush_result = job.flush_mapping->flush();
            }
            if (job.telemetry != nullptr) {
                const auto duration = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        clock_type::now() - started).count());
                if (task == 0) job.telemetry->compiled_type_ns = duration;
                else if (task == 1) job.telemetry->compiled_runtime_prepare_ns = duration;
                else job.telemetry->compiled_flush_overlap_ns = duration;

                if (task == 1) {
                    job.telemetry->runtime_plan_links_ns =
                        job.runtime_plan_telemetry.links_ns;
                    job.telemetry->
                        runtime_plan_initializations_ns =
                        job.runtime_plan_telemetry.
                            initializations_ns;
                    job.telemetry->runtime_plan_link_slots =
                        job.runtime_plan_telemetry.link_slots;
                    job.telemetry->runtime_plan_live_links =
                        job.runtime_plan_telemetry.live_links;
                    job.telemetry->
                        runtime_plan_initializations =
                        job.runtime_plan_telemetry.
                            initializations;
                    job.telemetry->
                        runtime_plan_link_dereferences =
                        job.runtime_plan_telemetry.
                            link_dereferences;
                    job.telemetry->
                        runtime_plan_initialization_dereferences =
                        job.runtime_plan_telemetry.
                            initialization_dereferences;
                    job.telemetry->
                        runtime_plan_total_dereferences =
                        job.runtime_plan_telemetry.
                            total_dereferences;
                    job.telemetry->
                        runtime_plan_parallel_lanes =
                        job.runtime_plan_telemetry.
                            parallel_lanes;
                }
            }
        }
    }
};

struct compiled_first_touch_job final {
    std::span<std::byte> bytes;
    std::size_t lanes;
    static void run(void* raw, std::size_t lane) noexcept {
        auto& job = *static_cast<compiled_first_touch_job*>(raw);
        constexpr std::size_t block_size = 64 * 1024;
        const auto blocks = job.bytes.size() / block_size;
        const auto first = (blocks / job.lanes * lane +
            (std::min)(lane, blocks % job.lanes)) * block_size;
        const auto next = lane + 1;
        const auto last = next == job.lanes ? job.bytes.size() :
            (blocks / job.lanes * next + (std::min)(next, blocks % job.lanes)) * block_size;
        std::fill(job.bytes.begin() + first, job.bytes.begin() + last, std::byte{0});
    }
};

void first_touch_compiled_image(std::span<std::byte> bytes) noexcept {
    const auto lanes = (std::min)({bytes.size() / (4 * 1024 * 1024),
        execution_lane_capacity(), std::size_t{16}});
    if (lanes < 2) return;
    compiled_first_touch_job job{bytes, lanes};
    execution_lanes workers;
    if (succeeded(workers.start(lanes)))
        (void)workers.run(lanes, compiled_first_touch_job::run, &job);
    // Workers join before encoding. Failed/partial first-touch is harmless:
    // a freshly created mapping is already logically zero, and the encoder
    // still writes every payload byte and initializes all padding/index cells.
}

[[nodiscard]] full_persistence_result
persist_compiled(
    const project_artifact_layout& paths,
    const full_construction_context& context,
    full_construction_telemetry* telemetry = nullptr,
    bool durable = true) noexcept {

    using clock_type = std::chrono::steady_clock;
    auto stage_started = telemetry != nullptr ? clock_type::now() : clock_type::time_point{};
    const auto checkpoint = [&](std::uint64_t full_construction_telemetry::* field) noexcept {
        if (telemetry == nullptr) return;
        const auto now = clock_type::now();
        telemetry->*field = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - stage_started).count());
        stage_started = now;
    };

    compiled_project_layout layout;

    const auto prepared =
        prepare_compiled_project_layout(
            context.strings,
            context.identities,
            context.G,
            context.assigns,
            context.files,
            context.sources,
            layout,
            !durable);

    if (prepared !=
        compiled_project_image_result::success) {

        return prepared ==
                compiled_project_image_result::failed
            ? persistence_io_failure(
                full_persistence_stage::prepare)
            : persistence_invalid(
                full_persistence_stage::prepare);
    }

    checkpoint(&full_construction_telemetry::compiled_prepare_ns);
    writable_file_mapping mapping;

    if (mapping.create(
            paths.compiled,
            layout.size()) !=
        writable_file_mapping_result::success) {

        return persistence_io_failure(
            full_persistence_stage::create);
    }

    first_touch_compiled_image(mapping.bytes());
    checkpoint(&full_construction_telemetry::compiled_map_ns);
    compiled_project_view compiled;
    // Only non-durable PUBLISH may consume the encoder's just-validated view.
    // Same writable mapping, no mutation between encode and this consumer.
    const bool reuse_validated = !durable && shared_link_index_experiment::reuse_enabled();
    const auto encoded =
        encode_compiled_project_image(
            context.strings,
            context.identities,
            context.G,
            context.assigns,
            context.files,
            context.sources,
            layout,
            mapping.bytes(), reuse_validated ? &compiled : nullptr);

    if (encoded !=
        compiled_project_image_result::success) {

        return encoded ==
                compiled_project_image_result::failed
            ? persistence_io_failure(
                full_persistence_stage::encode)
            : persistence_invalid(
                full_persistence_stage::encode);
    }

    checkpoint(&full_construction_telemetry::compiled_encode_ns);
    if (reuse_validated ? !compiled.valid() :
        compiled.bind(mapping.bytes()) != compiled_project_image_result::success) {
        return persistence_invalid(
            full_persistence_stage::validate);
    }

    // Every persisted full construction gets a fresh generation. No opt-in.
    const auto generation=artifact_generation::generate();
    {
        auto bytes=mapping.bytes();
        if (!artifact_generation::stamp_compiled(bytes,generation))
            return persistence_io_failure(full_persistence_stage::encode);
        artifact_generation::write(bytes,artifact_generation::compiled_crc,std::uint64_t{0});
        artifact_generation::write(bytes,artifact_generation::compiled_crc,
            persistence_crc64(bytes.first(compiled_project_header_size)));
    }
    checkpoint(&full_construction_telemetry::compiled_validate_ns);
    shm_layout runtime_layout;

    if (prepare_shm_layout(
            compiled,
            context.settings.abi,
            runtime_layout) !=
        shm_layout_result::success) {
        return persistence_invalid(
            full_persistence_stage::prepare);
    }

    checkpoint(&full_construction_telemetry::compiled_layout_ns);
    shm_type_batch runtime_type;
    shm_runtime_v2 runtime_plan;
    physical_plan_job plan_job{compiled, context.settings.abi, runtime_layout,
        runtime_type, runtime_plan, telemetry};
    // Encode-only staging is restricted to non-durable PUBLISH.
    plan_job.stage_publish_links = !durable;
    execution_lanes plan_workers;
    const auto lane_capacity = execution_lane_capacity();
    // Avoid an extra worker for small images or machines with fewer than
    // three lanes. Both files still flush synchronously on that path.
    if (durable && lane_capacity >= 3 && mapping.bytes().size() >= 8 * 1024 * 1024)
        plan_job.flush_mapping = &mapping;
    plan_job.active_lanes = (std::min)(
        plan_job.flush_mapping != nullptr ? std::size_t{3} : std::size_t{2}, lane_capacity);
    if (!durable && rpp01::outer_serial()) plan_job.active_lanes = 1;
    rpp01::lanes("outer", plan_job.active_lanes);
    if (plan_job.active_lanes == 0 ||
        !succeeded(rpp01::measured("outer_start", [&]() { return plan_workers.start(plan_job.active_lanes); })) ||
        !succeeded(rpp01::measured("outer_dispatch", [&]() { return plan_workers.run(plan_job.active_lanes, physical_plan_job::run, &plan_job); }))) {
        return persistence_io_failure(full_persistence_stage::prepare);
    }
    if (plan_job.flush_mapping != nullptr &&
        plan_job.flush_result != writable_file_mapping_result::success)
        return persistence_io_failure(full_persistence_stage::flush);
    if (plan_job.type_result != shm_type_batch_result::success ||
        plan_job.runtime_result != shm_runtime_v2_result::success) {

        return persistence_invalid(
            full_persistence_stage::prepare);
    }

    checkpoint(&full_construction_telemetry::compiled_plan_ns);
    compiled_project_runtime_type_counts
        runtime_type_counts;

    shm_type_batch_compiled_counts(
        runtime_type,
        runtime_type_counts);

    runtime_project_layout runtime_image_layout;

    if (prepare_runtime_project_layout(
            compiled,
            runtime_type_counts,
            runtime_image_layout,
            &runtime_plan) !=
        runtime_project_image_result::success) {

        return persistence_invalid(
            full_persistence_stage::prepare);
    }

    writable_file_mapping runtime_mapping;

    if (runtime_mapping.create(
            paths.runtime,
            runtime_image_layout.size()) !=
        writable_file_mapping_result::success) {

        return persistence_io_failure(
            full_persistence_stage::create);
    }

    if (encode_runtime_project_image(
            runtime_image_layout,
            runtime_mapping.bytes()) !=
        runtime_project_image_result::success) {

        return persistence_invalid(
            full_persistence_stage::validate);
    }

    // Preserve fe9d4ab profile counter names for benchmark continuity.
    // The former compiled.bin "remap" stage now allocates runtime.bin.
    checkpoint(
        &full_construction_telemetry::
            compiled_remap_ns);

    if (encode_shm_layout_columns(
            runtime_layout,
            context.settings.abi,
            runtime_mapping.bytes()) !=
        shm_layout_result::success) {

        return persistence_invalid(
            full_persistence_stage::encode);
    }

    checkpoint(
        &full_construction_telemetry::
            compiled_abi_encode_ns);

    if (encode_shm_type_batch_physical_columns(
            runtime_type,
            runtime_mapping.bytes()) !=
        shm_type_batch_result::success) {

        return persistence_invalid(
            full_persistence_stage::encode);
    }

    checkpoint(
        &full_construction_telemetry::
            compiled_type_encode_ns);

    if (encode_shm_runtime_v2_physical_columns(
            runtime_plan,
            runtime_layout,
            runtime_mapping.bytes()) !=
        shm_runtime_v2_result::success) {

        return persistence_invalid(
            full_persistence_stage::encode);
    }

    // An unsealed or mismatched primary pair cannot enter resident creation.
    // Complete the pair only after every physical column was encoded.
    if (!artifact_generation::stamp_runtime(runtime_mapping.bytes(),generation))
        return persistence_io_failure(full_persistence_stage::encode);
    // PUBLISH owns physical correctness. LOAD only attaches mmap views.
    checkpoint(&full_construction_telemetry::compiled_runtime_encode_ns);
    if (telemetry != nullptr) {
        telemetry->compiled_physical_ns = telemetry->compiled_abi_encode_ns +
            telemetry->compiled_type_encode_ns + telemetry->compiled_runtime_encode_ns;
    }

    if (durable) {
        if ((plan_job.flush_mapping == nullptr && mapping.flush() !=
                writable_file_mapping_result::success) ||
            runtime_mapping.flush() !=
                writable_file_mapping_result::success) {

            return persistence_io_failure(
                full_persistence_stage::flush);
        }

        checkpoint(&full_construction_telemetry::compiled_flush_ns);
    }
    return persistence_success();
}

[[nodiscard]] full_persistence_result
persist_source_save(
    const project_artifact_layout& paths,
    const full_construction_context& context) noexcept {

    source_save_layout layout;

    const source_save_build_options options{
        context.change_checkpoint};

    const auto prepared =
        prepare_source_save_layout(
            context.files,
            context.sources,
            options,
            layout);

    if (prepared !=
        source_save_result::success) {

        return prepared ==
                source_save_result::failed
            ? persistence_io_failure(
                full_persistence_stage::prepare)
            : persistence_invalid(
                full_persistence_stage::prepare);
    }

    writable_file_mapping mapping;

    if (mapping.create(
            paths.source_save,
            layout.size()) !=
        writable_file_mapping_result::success) {

        return persistence_io_failure(
            full_persistence_stage::create);
    }

    const auto encoded =
        encode_source_save_image(
            context.files,
            context.sources,
            layout,
            mapping.bytes());

    if (encoded !=
        source_save_result::success) {

        return encoded ==
                source_save_result::failed
            ? persistence_io_failure(
                full_persistence_stage::encode)
            : persistence_invalid(
                full_persistence_stage::encode);
    }

    const auto validated =
        validate_source_save_image(
            mapping.bytes());

    if (validated !=
        source_save_result::success) {

        return validated ==
                source_save_result::failed
            ? persistence_io_failure(
                full_persistence_stage::validate)
            : persistence_invalid(
                full_persistence_stage::validate);
    }

    if (mapping.flush() !=
        writable_file_mapping_result::success) {

        return persistence_io_failure(
            full_persistence_stage::flush);
    }

    return persistence_success();
}

[[nodiscard]] full_persistence_result
persist_database(
    const project_artifact_layout& paths,
    const full_construction_context& context) noexcept {

    database_layout layout;

    const auto prepared =
        prepare_database_layout(
            context.files,
            context.lexical,
            layout);

    if (prepared !=
        database_image_result::success) {

        return prepared ==
                database_image_result::failed
            ? persistence_io_failure(
                full_persistence_stage::prepare)
            : persistence_invalid(
                full_persistence_stage::prepare);
    }

    writable_file_mapping mapping;

    if (mapping.create(
            paths.database,
            layout.size()) !=
        writable_file_mapping_result::success) {

        return persistence_io_failure(
            full_persistence_stage::create);
    }

    const auto encoded =
        encode_database_image(
            context.files,
            context.lexical,
            layout,
            mapping.bytes());

    if (encoded !=
        database_image_result::success) {

        return encoded ==
                database_image_result::failed
            ? persistence_io_failure(
                full_persistence_stage::encode)
            : persistence_invalid(
                full_persistence_stage::encode);
    }

    const auto validated =
        verify_database_image(
            mapping.bytes(),
            context.files,
            context.lexical);

    if (validated !=
        database_image_result::success) {

        return validated ==
                database_image_result::failed
            ? persistence_io_failure(
                full_persistence_stage::validate)
            : persistence_invalid(
                full_persistence_stage::validate);
    }

    if (mapping.flush() !=
        writable_file_mapping_result::success) {

        return persistence_io_failure(
            full_persistence_stage::flush);
    }

    return persistence_success();
}

[[nodiscard]] full_persistence_result
persist_manifest(
    const project_artifact_layout& paths,
    const full_construction_context& context) noexcept {

    project_configuration_manifest_layout layout;

    const auto prepared =
        prepare_project_configuration_manifest_layout(
            context.manifest,
            layout);

    if (prepared !=
        project_configuration_manifest_store_result::success) {

        return prepared ==
                project_configuration_manifest_store_result::io_failed
            ? persistence_io_failure(
                full_persistence_stage::prepare)
            : persistence_invalid(
                full_persistence_stage::prepare);
    }

    writable_file_mapping mapping;

    if (mapping.create(
            paths.manifest,
            layout.size()) !=
        writable_file_mapping_result::success) {

        return persistence_io_failure(
            full_persistence_stage::create);
    }

    const auto encoded =
        encode_project_configuration_manifest(
            context.manifest,
            layout,
            mapping.bytes());

    if (encoded !=
        project_configuration_manifest_store_result::success) {

        return encoded ==
                project_configuration_manifest_store_result::io_failed
            ? persistence_io_failure(
                full_persistence_stage::encode)
            : persistence_invalid(
                full_persistence_stage::encode);
    }

    if (mapping.flush() !=
        writable_file_mapping_result::success) {

        return persistence_io_failure(
            full_persistence_stage::flush);
    }

    return persistence_success();
}

struct full_persistence_job final {
    const project_artifact_layout& paths;
    const full_construction_context& context;
    full_construction_telemetry* telemetry = nullptr;
    bool durable = true;

    std::size_t active_lanes = 1;
    std::size_t artifact_count =
        full_persistence_artifact_count;

    std::array<
        full_persistence_result,
        full_persistence_artifact_count>
        results{};
};

void persist_full_artifacts(
    void* value,
    std::size_t lane) noexcept {

    auto& job =
        *static_cast<full_persistence_job*>(
            value);

    for (std::size_t index = lane;
         index < job.artifact_count;
         index += job.active_lanes) {

        switch (
            static_cast<full_persistence_artifact>(
                index)) {

        case full_persistence_artifact::compiled:
            job.results[index] =
                persist_compiled(
                    job.paths,
                    job.context,
                    job.telemetry,
                    job.durable);
            break;

        case full_persistence_artifact::source:
            job.results[index] =
                persist_source_save(
                    job.paths,
                    job.context);
            break;

        case full_persistence_artifact::database:
            job.results[index] =
                persist_database(
                    job.paths,
                    job.context);
            break;

        case full_persistence_artifact::manifest:
            job.results[index] =
                persist_manifest(
                    job.paths,
                    job.context);
            break;

        case full_persistence_artifact::count:
            break;
        }
    }
}

[[nodiscard]] std::string_view
persistence_stage_detail(
    full_persistence_stage stage) noexcept {

    switch (stage) {
    case full_persistence_stage::prepare:
        return "BUILD-acceleration artifact layout preparation failed";
    case full_persistence_stage::create:
        return "BUILD-acceleration artifact writable mapping creation failed";
    case full_persistence_stage::encode:
        return "BUILD-acceleration artifact direct encoding failed";
    case full_persistence_stage::validate:
        return "BUILD-acceleration artifact cold validation failed";
    case full_persistence_stage::flush:
        return "BUILD-acceleration artifact flush failed";
    case full_persistence_stage::dispatch:
        return "BUILD-acceleration artifact parallel persistence dispatch failed";
    case full_persistence_stage::none:
        break;
    }

    return "BUILD-acceleration artifact persistence failed";
}

void emit_build_cache_warning(
    const full_persistence_result& result,
    const std::filesystem::path& path,
    const diagnostic_descriptor& io_descriptor,
    const diagnostic_descriptor& invalid_descriptor,
    operation_id operation,
    diagnostic_collection& diagnostics) {

    if (result.status ==
        full_persistence_status::success) {

        return;
    }

    const auto& descriptor =
        result.status ==
                full_persistence_status::invalid
            ? invalid_descriptor
            : io_descriptor;

    diagnostics.emit(
        diagnostic(
            descriptor,
            operation)
            .severity(
                diagnostic_severity::warning)
            .file(path)
            .detail(
                persistence_stage_detail(
                    result.stage))
            .build());
}

}

server_status construct_full_project(
    const std::filesystem::path& project_path,
    const server_settings_configuration& settings,
    full_construction_mode mode,
    operation_id operation,
    diagnostic_collection& diagnostics,
    std::unique_ptr<project>& output,
    full_construction_telemetry* telemetry) {

    output.reset();
    if (telemetry != nullptr) {
        const auto detailed = telemetry->detailed_source;
        const auto phase_only = telemetry->phase_only;
        *telemetry = {};
        telemetry->detailed_source = detailed;
        telemetry->phase_only = phase_only;
        telemetry->acquisition_change_tokens = mode != full_construction_mode::publish;
        telemetry->persistence_flush_enabled = mode != full_construction_mode::publish;
    }
    using clock_type = std::chrono::steady_clock;
    struct operation_probe final {
        full_construction_telemetry* telemetry;
        clock_type::time_point started;
        ~operation_probe() noexcept {
            if (telemetry) telemetry->operation_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    clock_type::now() - started).count());
        }
    } operation_timer{telemetry, telemetry ? clock_type::now() : clock_type::time_point{}};
    const auto elapsed_ns = [](clock_type::time_point begin) noexcept {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                clock_type::now() - begin).count());
    };
    const auto cleanup_started = telemetry != nullptr
        ? clock_type::now() : clock_type::time_point{};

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
                    "Cannot construct Project artifact layout")
                .build());

        return server_status::io_error;
    }

    if (remove_project_artifacts(
            layout) !=
        project_artifact_io_result::success) {

        const auto& descriptor =
            mode == full_construction_mode::publish
            ? diagnostics::project_publish_cleanup_failed
            : diagnostics::project_rebuild_cleanup_failed;

        diagnostics.emit(
            diagnostic(
                descriptor,
                operation)
                .file(layout.root)
                .detail(
                    mode == full_construction_mode::publish
                    ? "PUBLISH could not remove the previous artifact set before full source construction"
                    : "REBUILD could not remove the complete persisted artifact set before starting the fresh lineage")
                .build());

        return server_status::io_error;
    }
    if (telemetry != nullptr) { telemetry->cleanup_ns = elapsed_ns(cleanup_started); }

    const auto rebuilt =
        [&]() -> server_status {

    const auto setup_started = telemetry ? clock_type::now() : clock_type::time_point{};
    clock_type::time_point release_started{};
    // Declared before context: destruction is timed after all its members die.
    struct release_probe final {
        full_construction_telemetry* telemetry;
        clock_type::time_point& started;
        ~release_probe() noexcept {
            if (telemetry && started != clock_type::time_point{})
                telemetry->transient_release_ns += static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        clock_type::now() - started).count());
        }
    } release_timer{telemetry, release_started};

#ifdef CW_CONSTRUCTION_EARLY_RELEASE_AB
    std::optional<full_construction_context> context_storage{std::in_place, settings};
    auto& context = *context_storage;
#else
    full_construction_context context{
        settings};
#endif
#ifdef CW_CANONICALIZER_TRACE
    canonicalizer01::capture_session capture{&context.strings, &context.identities};
#endif

    // Only REBUILD creates a reusable BUILD lineage. PUBLISH deliberately
    // performs no BUILD-acceleration capture.
    if (mode ==
        full_construction_mode::rebuild) {

        // Capture before file acquisition. Any later physical change is visible
        // to the next BUILD journal scan.
        (void)capture_file_change_checkpoint(
            project_path,
            context.change_checkpoint);
    }

    if (mode == full_construction_mode::publish) {
        const auto owned = context.files.configure_publish_acquisition();
        if (!succeeded(owned)) return owned;
    }

    const auto configuration_started = telemetry != nullptr
        ? clock_type::now() : clock_type::time_point{};
    if (telemetry) telemetry->context_setup_ns = elapsed_ns(setup_started);
    const auto composed =
        compose_project_configuration(
            project_path,
            operation,
            diagnostics,
            context.manifest,
            context.files,
            context.preprocessor);
    if (telemetry != nullptr) { telemetry->configuration_ns = elapsed_ns(configuration_started); }

    if (!succeeded(composed)) {
        return composed;
    }

    const auto frontend_root_count =
        context.files.size();

    source_preparation_failure failure;

    const auto lexical_started = telemetry != nullptr
        ? clock_type::now() : clock_type::time_point{};
    const auto prepared_sources =
        prepare_source_lexical_state(
            context.files,
            context.lexical,
            &failure,
            mode == full_construction_mode::publish
                ? initial_lexical_scope::source_only
                : initial_lexical_scope::all_roots);
    if (telemetry != nullptr) { telemetry->lexical_ns = elapsed_ns(lexical_started); }

    if (!succeeded(prepared_sources)) {
        if (failure.kind ==
                source_preparation_failure_kind::lexical &&
            failure.file) {

            const source_range range{
                failure.lexical.offset,
                failure.lexical.length,
            };

            const auto emitted =
                emit_source_failure(
                    context.files,
                    failure.file,
                    range,
                    diagnostics::project_lexical_error,
                    lexical_error_message(
                        failure.lexical.reason),
                    operation,
                    diagnostics);

            return succeeded(emitted)
                ? prepared_sources
                : emitted;
        }

        return prepared_sources;
    }

    const auto assign_started = telemetry != nullptr
        ? clock_type::now() : clock_type::time_point{};
    const auto assignments_materialized =
        materialize_assign_inputs(
            context.files);

    if (!succeeded(
            assignments_materialized)) {

        return assignments_materialized;
    }

    assign_parse_failure assign_failure;

    const auto assignments_parsed =
        parse_assign_inputs(
            context.files,
            context.assigns,
            &assign_failure);
    if (telemetry != nullptr) { telemetry->assign_ns = elapsed_ns(assign_started); }

    if (!succeeded(assignments_parsed)) {
        if (assign_failure.file) {
            const source_range range{
                assign_failure.offset,
                assign_failure.length,
            };

            const auto emitted =
                emit_source_failure(
                    context.files,
                    assign_failure.file,
                    range,
                    diagnostics::project_assign_invalid,
                    assign_failure.detail.empty()
                        ? std::string_view{
                            "Assign input is invalid"}
                        : assign_failure.detail,
                    operation,
                    diagnostics);

            return succeeded(emitted)
                ? assignments_parsed
                : emitted;
        }

        return assignments_parsed;
    }

    context.sources.set_build_acceleration_capture(
        mode == full_construction_mode::rebuild);
    if (mode == full_construction_mode::publish)
        context.G.configure_publish_default_links();

    parser_failure semantic_failure;
    std::vector<parser_warning>
        semantic_warnings;

    const auto semantic_started = telemetry != nullptr
        ? clock_type::now() : clock_type::time_point{};
    semantic_parse_telemetry semantic_telemetry;
    semantic_telemetry.phase_only = telemetry != nullptr && telemetry->phase_only;
    semantic_telemetry.detailed_source = telemetry != nullptr && telemetry->detailed_source;
    const auto parsed =
        parse_semantic_project(
            context.files,
            context.lexical,
            frontend_root_count,
            context.preprocessor,
            context.strings,
            context.identities,
            context.G,
            context.sources,
            &semantic_failure,
            &semantic_warnings,
            telemetry != nullptr ? &semantic_telemetry : nullptr,
            mode == full_construction_mode::publish);
    if (telemetry != nullptr) {
        telemetry->semantic_ns = elapsed_ns(semantic_started);
        telemetry->header_ns = semantic_telemetry.header_ns;
        telemetry->header_v2_selected = semantic_telemetry.header_v2_selected;
        telemetry->header_v2_model_ns = semantic_telemetry.header_v2_model_ns;
        telemetry->header_v2_model_files = semantic_telemetry.header_v2_model_files;
        telemetry->header_v2_model_declarations = semantic_telemetry.header_v2_model_declarations;
        telemetry->header_v2_model_dispatched = semantic_telemetry.header_v2_model_dispatched;
        telemetry->header_v2_model_roots = semantic_telemetry.header_v2_model_roots;
        telemetry->header_v2_model_missing = semantic_telemetry.header_v2_model_missing;
        telemetry->header_v2_model_decode_failed = semantic_telemetry.header_v2_model_decode_failed;
        telemetry->header_v2_model_directives = semantic_telemetry.header_v2_model_directives;
        telemetry->header_v2_model_syntax = semantic_telemetry.header_v2_model_syntax;
        telemetry->header_v2_model_predefines = semantic_telemetry.header_v2_model_predefines;
        telemetry->header_v2_model_allocations = semantic_telemetry.header_v2_model_allocations;
        telemetry->header_v2_model_empty = semantic_telemetry.header_v2_model_empty;
        telemetry->header_v2_effective_ns = semantic_telemetry.header_v2_effective_ns;
        telemetry->header_v2_effective_model_ns = semantic_telemetry.header_v2_effective_model_ns;
        telemetry->header_v2_effective_records = semantic_telemetry.header_v2_effective_records;
        telemetry->header_v2_effective_fields = semantic_telemetry.header_v2_effective_fields;
        telemetry->header_v2_effective_constructors = semantic_telemetry.header_v2_effective_constructors;
        telemetry->header_v2_effective_committed = semantic_telemetry.header_v2_effective_committed;
        telemetry->header_v2_roots = semantic_telemetry.header_v2_roots;
        telemetry->header_v2_physical_ns = semantic_telemetry.header_v2_physical_ns;
        telemetry->header_v2_prepared_files = semantic_telemetry.header_v2_prepared_files;
        telemetry->header_v2_lexed_files = semantic_telemetry.header_v2_lexed_files;
        telemetry->header_v2_lexer_token_count = semantic_telemetry.header_v2_lexer_token_count;
        telemetry->header_v2_compact_word_count = semantic_telemetry.header_v2_compact_word_count;
        telemetry->header_v2_include_records = semantic_telemetry.header_v2_include_records;
        telemetry->header_v2_active_includes = semantic_telemetry.header_v2_active_includes;
        telemetry->header_v2_definitions = semantic_telemetry.header_v2_definitions;
        telemetry->header_v2_aliases = semantic_telemetry.header_v2_aliases;
        telemetry->include_ns = semantic_telemetry.include_ns;
        telemetry->include_count = semantic_telemetry.include_count;
        telemetry->include_lexical_ns = semantic_telemetry.include_lexical_ns;
        telemetry->prepared_include_count = semantic_telemetry.prepared_include_count;
        telemetry->source_ns = semantic_telemetry.source_ns;
        telemetry->source_object_ns = semantic_telemetry.source_object_ns;
        telemetry->source_assignment_ns = semantic_telemetry.source_assignment_ns;
        telemetry->source_link_ns = semantic_telemetry.source_link_ns;
        telemetry->source_endpoint_ns = semantic_telemetry.source_endpoint_ns;
        telemetry->source_member_ns = semantic_telemetry.source_member_ns;
        telemetry->header_member_lookups =
            semantic_telemetry.header_member_lookups;
        telemetry->header_member_lookup_probes =
            semantic_telemetry.header_member_lookup_probes;
        telemetry->source_member_lookups =
            semantic_telemetry.source_member_lookups;
        telemetry->source_member_lookup_probes =
            semantic_telemetry.source_member_lookup_probes;
        telemetry->source_initialization_commit_ns = semantic_telemetry.source_initialization_commit_ns;
        telemetry->source_link_commit_ns = semantic_telemetry.source_link_commit_ns;
        telemetry->source_provenance_ns = semantic_telemetry.source_provenance_ns;
        telemetry->source_decode_ns = semantic_telemetry.source_decode_ns;
        telemetry->source_intern_ns = semantic_telemetry.source_intern_ns;
        telemetry->source_token_count = semantic_telemetry.source_token_count;
        telemetry->source_ready_cursor_token_count = semantic_telemetry.source_ready_cursor_token_count;
        telemetry->source_compact_cursor_token_count = semantic_telemetry.source_compact_cursor_token_count;
        telemetry->source_compact_word_count = semantic_telemetry.source_compact_word_count;

        telemetry->source_identifier_count = semantic_telemetry.source_identifier_count;

        telemetry->header_scope_ns = semantic_telemetry.header_scope_ns;
        telemetry->header_record_ns = semantic_telemetry.header_record_ns;
        telemetry->header_declared_type_ns = semantic_telemetry.header_declared_type_ns;
        telemetry->header_type_specifier_ns = semantic_telemetry.header_type_specifier_ns;
        telemetry->header_declarator_ns = semantic_telemetry.header_declarator_ns;
        telemetry->header_scope_calls = semantic_telemetry.header_scope_calls;
        telemetry->header_record_count = semantic_telemetry.header_record_count;
        telemetry->header_data_members = semantic_telemetry.header_data_members;
        telemetry->header_special_member_paths = semantic_telemetry.header_special_member_paths;
        telemetry->header_constructors = semantic_telemetry.header_constructors;
        telemetry->header_access_labels = semantic_telemetry.header_access_labels;
        telemetry->header_advance_calls = semantic_telemetry.header_advance_calls;
        telemetry->header_peek_calls = semantic_telemetry.header_peek_calls;
        telemetry->header_at_checks = semantic_telemetry.header_at_checks;
        telemetry->header_input_next_calls = semantic_telemetry.header_input_next_calls;
        telemetry->header_buffered_advance_calls = semantic_telemetry.header_buffered_advance_calls;
        telemetry->header_declared_type_calls = semantic_telemetry.header_declared_type_calls;
        telemetry->header_type_specifier_calls = semantic_telemetry.header_type_specifier_calls;
        telemetry->header_declarator_calls = semantic_telemetry.header_declarator_calls;
        telemetry->header_type_identity_lookups = semantic_telemetry.header_type_identity_lookups;
        telemetry->header_type_identity_scope_steps = semantic_telemetry.header_type_identity_scope_steps;
        telemetry->header_find_type_calls = semantic_telemetry.header_find_type_calls;
        telemetry->header_read_type_calls = semantic_telemetry.header_read_type_calls;
        telemetry->header_dependency_adds = semantic_telemetry.header_dependency_adds;
        telemetry->header_derive_calls = semantic_telemetry.header_derive_calls;
        telemetry->header_declare_record_calls = semantic_telemetry.header_declare_record_calls;
        telemetry->header_define_record_calls = semantic_telemetry.header_define_record_calls;


        telemetry->source_root_count =
            semantic_telemetry.source_root_count;
        telemetry->source_lexer_token_count = semantic_telemetry.source_lexer_token_count;
        telemetry->source_root_setup_ns =
            semantic_telemetry.source_root_setup_ns;
        telemetry->source_overlap_prepared = semantic_telemetry.source_overlap_prepared;
        telemetry->source_overlap_snapshot_ns = semantic_telemetry.source_overlap_snapshot_ns;
        telemetry->source_overlap_prepare_ns = semantic_telemetry.source_overlap_prepare_ns;
        telemetry->source_overlap_wait_ns = semantic_telemetry.source_overlap_wait_ns;

        telemetry->source_replay_ns =
            semantic_telemetry.source_replay_ns;
        telemetry->source_root_finish_ns =
            semantic_telemetry.source_root_finish_ns;
        telemetry->source_object_statements =
            semantic_telemetry.source_object_statements;
        telemetry->source_value_assignment_statements =
            semantic_telemetry.source_value_assignment_statements;
        telemetry->source_link_statements =
            semantic_telemetry.source_link_statements;
        telemetry->source_model_direct_assignments =
            semantic_telemetry.source_model_direct_assignments;
        telemetry->source_string_assignment_statements =
            semantic_telemetry.source_string_assignment_statements;
        telemetry->source_string_assignment_elements =
            semantic_telemetry.source_string_assignment_elements;
        telemetry->source_string_assignment_ns =
            semantic_telemetry.source_string_assignment_ns;
        telemetry->source_endpoint_count =
            semantic_telemetry.source_endpoint_count;
        telemetry->source_endpoint_steps =
            semantic_telemetry.source_endpoint_steps;

        telemetry->source_endpoint_direct_members =
            semantic_telemetry.source_endpoint_direct_members;
        telemetry->source_endpoint_path_endpoints =
            semantic_telemetry.source_endpoint_path_endpoints;
        telemetry->source_endpoint_member_steps =
            semantic_telemetry.source_endpoint_member_steps;
        telemetry->source_endpoint_array_steps =
            semantic_telemetry.source_endpoint_array_steps;
        telemetry->source_endpoint_dereference_steps =
            semantic_telemetry.source_endpoint_dereference_steps;
        telemetry->source_endpoint_base_steps =
            semantic_telemetry.source_endpoint_base_steps;

        telemetry->graph_endpoint_paths =
            static_cast<std::uint64_t>(
                context.G.endpoint_path_count());
        telemetry->graph_endpoint_path_steps =
            static_cast<std::uint64_t>(
                context.G.endpoint_path_step_count());

        telemetry->source_finalize_ns = semantic_telemetry.finalize_ns;
    }

    const auto return_parse_failure = [&]() -> server_status {
        if (semantic_failure.file) {
            const auto emitted =
                emit_source_failure(
                    context.files,
                    semantic_failure.file,
                    semantic_failure.source,
                    semantic_failure.kind ==
                            parser_failure_kind::
                                lexical
                        ? diagnostics::
                            project_lexical_error
                        : semantic_failure.kind ==
                                parser_failure_kind::
                                    preprocessing
                            ? diagnostics::
                                project_preprocessing_error
                            : diagnostics::
                                project_semantic_error,
                    semantic_failure.detail.empty()
                        ? std::string_view{
                            "Parser/Semantic construction failed"}
                        : semantic_failure.detail,
                    operation,
                    diagnostics);

            return succeeded(emitted)
                ? parsed
                : emitted;
        }

        return parsed;
    };

    // PUBLISH has already failed. Return its parser diagnostic without
    // materializing accumulated non-fatal warnings and their source maps.
    if (!succeeded(parsed) && mode == full_construction_mode::publish) {
        return return_parse_failure();
    }

    const auto post_semantic_started = telemetry ? clock_type::now() : clock_type::time_point{};
    const auto warnings_emitted =
        emit_parser_warnings(
            context.files,
            semantic_warnings,
            operation,
            diagnostics,
            mode == full_construction_mode::publish);

    if (telemetry) telemetry->warnings_ns = elapsed_ns(post_semantic_started);
    if (!succeeded(warnings_emitted)) {
        return warnings_emitted;
    }

    if (!succeeded(parsed)) {
        return return_parse_failure();
    }

    const auto topology_started = telemetry ? clock_type::now() : clock_type::time_point{};
    const auto topology_finalized =
        context.files.
            finalize_dependency_topology();

    if (telemetry) telemetry->topology_ns = elapsed_ns(topology_started);
    if (!succeeded(topology_finalized)) {
        return topology_finalized;
    }

    if (ensure_project_artifact_directory(
            layout) !=
        project_artifact_io_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_compiled_io_failed,
                operation)
                .file(layout.compiled)
                .detail(
                    "Cannot create the Project artifact directory")
                .build());

        return server_status::io_error;
    }

    const auto persistence_started = telemetry != nullptr
        ? clock_type::now() : clock_type::time_point{};
    if (telemetry) telemetry->post_semantic_ns = elapsed_ns(post_semantic_started);
    full_persistence_job persistence{
        layout,
        context,
        telemetry};
    persistence.durable = mode != full_construction_mode::publish;

    persistence.artifact_count =
        mode == full_construction_mode::publish
        ? 1
        : full_persistence_artifact_count;

    auto active_lanes =
        execution_lane_capacity();

    if (active_lanes == 0) {
        active_lanes = 1;
    }

    if (active_lanes >
        persistence.artifact_count) {

        active_lanes =
            persistence.artifact_count;
    }

    persistence.active_lanes =
        active_lanes;

    bool parallel_started = false;
    server_status parallel_status =
        server_status::success;

    {
        execution_lanes lanes;

        const auto started =
            lanes.start(
                active_lanes);

        if (succeeded(started)) {
            parallel_started = true;

            parallel_status =
                lanes.run(
                    active_lanes,
                    persist_full_artifacts,
                    &persistence);
        }
    }

    if (!parallel_started) {
        persistence.active_lanes = 1;

        persist_full_artifacts(
            &persistence,
            0);
    }
    else if (!succeeded(
                 parallel_status)) {

        const auto compiled_index =
            static_cast<std::size_t>(
                full_persistence_artifact::
                    compiled);

        if (persistence.results[
                compiled_index].status ==
            full_persistence_status::
                pending) {

            persistence.results[
                compiled_index] =
                    persist_compiled(
                        layout,
                        context,
                        telemetry,
                        persistence.durable);
        }

        for (std::size_t index = 1;
             index <
                persistence.artifact_count;
             ++index) {

            if (persistence.results[
                    index].status ==
                full_persistence_status::
                    pending) {

                persistence.results[
                    index] = {
                        full_persistence_status::
                            io_failed,
                        full_persistence_stage::
                            dispatch,
                    };
            }
        }
    }
    if (telemetry != nullptr) { telemetry->persistence_ns = elapsed_ns(persistence_started); }
    const auto post_persistence_started = telemetry ? clock_type::now() : clock_type::time_point{};

    const auto compiled_index =
        static_cast<std::size_t>(
            full_persistence_artifact::
                compiled);

    const auto& compiled_result =
        persistence.results[
            compiled_index];

    if (compiled_result.status !=
        full_persistence_status::success) {

        const auto& descriptor =
            compiled_result.status ==
                    full_persistence_status::
                        invalid
                ? diagnostics::
                    project_compiled_invalid
                : diagnostics::
                    project_compiled_io_failed;

        const auto detail =
            compiled_result.stage ==
                    full_persistence_stage::prepare
                ? std::string_view{
                    "Cannot prepare compiled.bin direct-encoding layout"}
                : compiled_result.stage ==
                        full_persistence_stage::create
                    ? std::string_view{
                        "Cannot create and memory-map compiled.bin for direct full-construction encoding"}
                    : compiled_result.stage ==
                            full_persistence_stage::encode
                        ? std::string_view{
                            "Direct compiled.bin encoding failed"}
                        : compiled_result.stage ==
                                full_persistence_stage::validate
                            ? std::string_view{
                                "Direct compiled.bin image failed structural or cold semantic validation"}
                            : std::string_view{
                                "Cannot flush direct compiled.bin mapping"};

        diagnostics.emit(
            diagnostic(
                descriptor,
                operation)
                .file(layout.compiled)
                .detail(detail)
                .build());

        return compiled_result.status ==
                full_persistence_status::io_failed
            ? server_status::io_error
            : server_status::
                project_artifact_invalid;
    }

    if (mode ==
        full_construction_mode::rebuild) {

        emit_build_cache_warning(
        persistence.results[
            static_cast<std::size_t>(
                full_persistence_artifact::source)],
        layout.source_save,
        diagnostics::project_source_save_io_failed,
        diagnostics::project_source_save_invalid,
        operation,
        diagnostics);

    emit_build_cache_warning(
        persistence.results[
            static_cast<std::size_t>(
                full_persistence_artifact::database)],
        layout.database,
        diagnostics::project_database_io_failed,
        diagnostics::project_database_invalid,
        operation,
        diagnostics);

    emit_build_cache_warning(
        persistence.results[
            static_cast<std::size_t>(
                full_persistence_artifact::manifest)],
        layout.manifest,
        diagnostics::project_manifest_io_failed,
        diagnostics::project_manifest_invalid,
        operation,
        diagnostics);
    }

    if (telemetry) telemetry->post_persistence_ns = elapsed_ns(post_persistence_started);
#if defined(CW_CONSTRUCTION_EARLY_RELEASE_AB) && !defined(CW_CANONICALIZER_TRACE)
    if (mode == full_construction_mode::publish && !detail::early_release_reference) {
        const auto begin = telemetry ? clock_type::now() : clock_type::time_point{};
        // Persistence has joined; resident publication reads only the two images.
        context_storage.reset();
        if (telemetry) telemetry->transient_release_ns = elapsed_ns(begin);
    }
#endif
    const auto resident_started = telemetry != nullptr
        ? clock_type::now() : clock_type::time_point{};
    read_only_file_mapping resident_mapping;

    if (rpp01::measured("resident_compiled_open", [&]() { return resident_mapping.open(
            layout.compiled); }) !=
        read_only_file_mapping_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_compiled_io_failed,
                operation)
                .file(layout.compiled)
                .detail(
                    "Cannot reopen final compiled.bin for resident publication")
                .build());

        return server_status::io_error;
    }

    compiled_project_view resident_compiled;

    if (rpp01::measured("resident_compiled_bind", [&]() { return resident_compiled.bind(
            resident_mapping.bytes()); }) !=
        compiled_project_image_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_compiled_invalid,
                operation)
                .file(layout.compiled)
                .detail(
                    "Final compiled.bin failed resident structural bind")
                .build());

        return server_status::
            project_artifact_invalid;
    }

    read_only_file_mapping resident_runtime_mapping;

    if (rpp01::measured("resident_runtime_open", [&]() { return resident_runtime_mapping.open(
            layout.runtime); }) !=
        read_only_file_mapping_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(layout.runtime)
                .detail(
                    "Cannot reopen final runtime.bin for resident publication")
                .build());

        return server_status::io_error;
    }

    runtime_project_view resident_runtime;

    if (rpp01::measured("resident_runtime_bind", [&]() { return resident_runtime.bind(
            resident_runtime_mapping.bytes()); }) !=
        runtime_project_image_result::success) {

        diagnostics.emit(
            diagnostic(
                diagnostics::project_runtime_failed,
                operation)
                .file(layout.runtime)
                .detail(
                    "Final runtime.bin failed resident structural bind")
                .build());

        return server_status::project_artifact_invalid;
    }

    const auto resident_result = rpp01::measured("resident_create", [&]() { return create_resident_project(
        project_path,
        settings,
        operation,
        diagnostics,
        std::move(resident_mapping),
        resident_compiled,
        std::move(resident_runtime_mapping),
        resident_runtime,
        output); });
    if (telemetry != nullptr) { telemetry->resident_ns = elapsed_ns(resident_started); }
    // Include remaining local destruction even when context was released early.
    if (telemetry) release_started = clock_type::now();
    return resident_result;
        }();

    if (succeeded(rebuilt)) {
        return rebuilt;
    }

    // The operation scope above is already destroyed here, including any open
    // mappings. Failed full construction must leave no mixed/stale artifact set.
    if (remove_project_artifacts(
            layout) !=
        project_artifact_io_result::success) {

        const auto& descriptor =
            mode == full_construction_mode::publish
            ? diagnostics::project_publish_cleanup_failed
            : diagnostics::project_rebuild_cleanup_failed;

        diagnostics.emit(
            diagnostic(
                descriptor,
                operation)
                .file(layout.root)
                .detail(
                    mode == full_construction_mode::publish
                    ? "Failed PUBLISH could not remove the incomplete artifact set"
                    : "Failed REBUILD could not remove the complete persisted artifact set")
                .build());

        return server_status::io_error;
    }

    return rebuilt;
}

}
