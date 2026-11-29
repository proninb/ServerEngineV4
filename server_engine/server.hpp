/*
 * Server request dispatcher and lifecycle controller.
 *
 * server owns transport-neutral request dispatch plus Project lifecycle routing.
 * Each Project mode owns its own temporary pipeline state; there is no universal
 * Project construction context. All requests execute on the Server control thread.
 */
#pragma once

#include "communication/server_request.hpp"
#include "communication/server_request_message.hpp"
#include "communication/server_response.hpp"
#include "communication/control/communication_control.hpp"
#include "diagnostics/diagnostic_collection.hpp"
#include "operation.hpp"
#include "project/ic/ic_catalog.hpp"
#include "project/task/runtime/task_manager.hpp"
#include "project/task/runtime/task_runtime_shm.hpp"
#include "server_context.hpp"
#include "server_status.hpp"

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <memory>
#include <thread>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

namespace cw::server {

class server final {
public:
    void enable_operation_diagnostics(bool enabled = true) noexcept { operation_diagnostics_enabled = enabled; }
    [[nodiscard]] server_status start(
        const std::filesystem::path& configuration_path,
        diagnostic_collection& diagnostics);

    [[nodiscard]] int run();

    [[nodiscard]] server_response execute(
        const server_request& request);

    [[nodiscard]] server_status load(
        const std::filesystem::path& project_path,
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status publish(
        const std::filesystem::path& project_path,
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status build(
        const std::filesystem::path& project_path,
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status rebuild(
        const std::filesystem::path& project_path,
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status unload(
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status snap_ic(
        const std::filesystem::path& path,
        snap_ic_options options,
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status reset_ic(
        const std::filesystem::path& path,
        reset_ic_options options,
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status delete_ic(
        const std::filesystem::path& path,
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status list_ic(
        ic_catalog& output,
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status run_project(
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status freeze_project(
        operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status kill_task(
        const std::string& id, operation_id operation,
        diagnostic_collection& diagnostics);

    [[nodiscard]] server_status start_task(
        const std::string& id, operation_id operation,
        diagnostic_collection& diagnostics);

    void shutdown() noexcept;

private:
    [[nodiscard]] server_status load_tasks(operation_id operation, diagnostic_collection& diagnostics,
        std::string_view selected = {});
    [[nodiscard]] server_status unload_tasks(operation_id operation, diagnostic_collection& diagnostics,
        std::string_view selected = {});
    [[nodiscard]] server_status run_project_tasks(
        operation_id operation, diagnostic_collection& diagnostics,
        bool start_all, std::string_view selected = {});
    [[nodiscard]] server_status step_project(operation_id operation, diagnostic_collection& diagnostics);
    [[nodiscard]] server_status kill_tasks(operation_id operation, diagnostic_collection& diagnostics);

    [[nodiscard]] server_status activate_project(
        std::unique_ptr<project> candidate,
        operation_id operation,
        diagnostic_collection& diagnostics,
        bool allow_cached_catalog = false);

    [[nodiscard]] server_response execute_message(
        const server_request_message& message);

    void execute_login(login_control_message& message);
    void execute_connection_close(connection_close_control_message& message) noexcept;
    void execute_client(client_control_message& message);

    [[nodiscard]] project_state current_project_state() const noexcept;
    void set_project_state(project_state state) noexcept;
    void update_system_datetime() noexcept;
    [[nodiscard]] operation_id next_operation() noexcept;

    // Scheduler holds this lock throughout a Task tick; lifecycle operations wait for the barrier.
    std::mutex scheduler_mutex;
    std::condition_variable scheduler_cv;
    std::thread scheduler_thread;
    bool scheduler_exit = false;
    bool scheduler_thread_enabled = false;
    bool scheduler_dedicated_active = false;
    bool scheduler_realtime_active = false;
    std::uint32_t scheduler_default_period_us = 2000;
    std::uint32_t scheduler_project_period_us = 2000;

    // Child lifetime ends before resident SHM lifetime.
    task_runtime::runtime_shm task_system_table;
    std::shared_ptr<void> task_variable_catalog;
    task_runtime::manager task_manager;
    std::uint64_t runtime_tick = 0;
    std::uint64_t model_cycle = 0;
    std::chrono::steady_clock::time_point next_task_tick{};
    bool scheduler_resync_requested = false; // guarded by scheduler_mutex
    bool task_runtime_failed = false;

    server_context context;
    project_state project_state_value = project_state::unloaded;
    std::uint64_t next_operation_value = 1;
    bool running = false;
    bool operation_diagnostics_enabled = false;
};

}
