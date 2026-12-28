#include "base.h"
#include "log.h"
#include "test_cases.h"
#include "test_support.h"

#include <cstdio>
#include <format>
#include <print>
#include <string>
#include <thread>

static char const* TEST_LOG_PATH = "slopstation_test_log.txt";
static constexpr u32 TEST_LOG_CAP_BYTES = 400;
static constexpr iz TEST_LOG_CAP_SLACK = 100;
static constexpr iz TEST_LOG_TRUNCATED_LIMIT = 1200;
static constexpr u32 TEST_LOG_THREAD_WRITES = 100;

static Str read_test_log(Arena* arena) {
  Str data;
  if (!file_read(arena, str_from_cstr(TEST_LOG_PATH), &data)) {
    return Str{};
  }
  return data;
}

void test_log() {
  Arena* arena = arena_create(4 << 20);
  DEFER({ arena_destroy(arena); });

  std::remove(TEST_LOG_PATH);

  // Filtering, including a per-channel override.
  slop::log::init(slop::log::Level::Info);
  check(!slop::log::enabled(slop::log::Channel::Gpu, slop::log::Level::Debug),
        "debug filtered at info");
  check(slop::log::enabled(slop::log::Channel::Gpu, slop::log::Level::Info),
        "info passes at info");
  slop::log::set_level(slop::log::Channel::Gpu, slop::log::Level::Off);
  check(
      !slop::log::enabled(slop::log::Channel::Gpu, slop::log::Level::Critical),
      "off silences a channel");
  slop::log::set_level(slop::log::Channel::Gpu, slop::log::Level::Info);

  check(slop::log::add_file_sink(str_from_cstr(TEST_LOG_PATH), 0),
        "file sink opens");

  u32 line = (u32)__LINE__ + 1;
  LOG_INFO(Gpu, "source check {}", 7);
  LOG_DEBUG(Gpu, "filtered debug");
  LOG_TRACE(Cpu, "filtered trace");
  slop::log::shutdown();

  Str text = read_test_log(arena);
  check(text.len > 0, "log file has content");
  check(str_contains(text, "source check 7"), "message written");
  check(!str_contains(text, "filtered debug"), "debug record filtered");
  check(!str_contains(text, "filtered trace"), "trace record filtered");
  check(str_contains(text, "test_base.cpp"), "source file recorded");
  std::string expected = std::format("test_base.cpp:{}", line);
  check(str_contains(text, str_from_cstr(expected.c_str())),
        "source line recorded");
  check(str_contains(text, "gpu"), "channel recorded");

  // One channel raised above the default.
  slop::log::init(slop::log::Level::Warning);
  slop::log::set_level(slop::log::Channel::Cdrom, slop::log::Level::Trace);
  check(slop::log::add_file_sink(str_from_cstr(TEST_LOG_PATH), 0),
        "file sink reopens");
  LOG_TRACE(Cdrom, "cdrom raised");
  LOG_TRACE(Gpu, "gpu stays quiet");
  slop::log::shutdown();
  text = read_test_log(arena);
  check(str_contains(text, "cdrom raised"), "raised channel writes");
  check(!str_contains(text, "gpu stays quiet"), "other channels stay filtered");

  // Size cap: the file keeps the newest records and never holds the first.
  std::remove(TEST_LOG_PATH);
  slop::log::init(slop::log::Level::Info);
  check(slop::log::add_file_sink(str_from_cstr(TEST_LOG_PATH),
                                 TEST_LOG_CAP_BYTES),
        "capped sink opens");
  for (u32 i = 0; i < 60; i++) {
    LOG_INFO(Core, "cap record id={:04}", i);
  }
  slop::log::shutdown();
  text = read_test_log(arena);
  check(text.len <= (iz)TEST_LOG_CAP_BYTES + TEST_LOG_CAP_SLACK,
        "capped file stays near the cap");
  check(!str_contains(text, "id=0000"), "oldest record was dropped");
  check(str_contains(text, "id=0059"), "newest record survives");

  // An unusable path is reported, not fatal.
  slop::log::init(slop::log::Level::Info);
  check(!slop::log::add_file_sink(
            str_from_cstr("slopstation_no_such_dir/none.log"), 0),
        "bad file path reported");
  slop::log::shutdown();

  // Concurrent writers produce whole lines only.
  std::remove(TEST_LOG_PATH);
  slop::log::init(slop::log::Level::Info);
  check(slop::log::add_file_sink(str_from_cstr(TEST_LOG_PATH), 0),
        "thread sink opens");
  std::thread first([]() {
    for (u32 i = 0; i < TEST_LOG_THREAD_WRITES; i++) {
      LOG_INFO(Machine, "thread a {}=end", i);
    }
  });
  std::thread second([]() {
    for (u32 i = 0; i < TEST_LOG_THREAD_WRITES; i++) {
      LOG_INFO(Machine, "thread b {}=end", i);
    }
  });
  first.join();
  second.join();
  slop::log::shutdown();
  text = read_test_log(arena);
  bool seen[2][TEST_LOG_THREAD_WRITES] = {};
  iz lines = 0;
  Str rest = text;
  while (rest.len > 0) {
    Cut cut = str_cut(rest, '\n');
    rest = cut.tail;
    Str record_line = cut.head;
    while (record_line.len > 0 &&
           (record_line[record_line.len - 1] == '\r' ||
            record_line[record_line.len - 1] == '\n')) {
      record_line = str_take_head(record_line, record_line.len - 1);
    }
    if (record_line.len == 0) {
      continue;
    }
    lines++;
    check(str_starts_with(record_line,
                          str_from_cstr("[machine] <info> test_base.cpp:")),
          "concurrent line has the record header");
    iz a_tag = str_find(record_line, str_from_cstr("thread a "));
    iz b_tag = str_find(record_line, str_from_cstr("thread b "));
    check((a_tag >= 0) != (b_tag >= 0),
          "concurrent line names exactly one writer");
    iz tag = a_tag >= 0 ? a_tag : b_tag;
    u32 writer = a_tag >= 0 ? 0 : 1;
    Str body{record_line.data + tag, record_line.len - tag};
    check(body.len > 9 + 4 && str_ends_with(body, str_from_cstr("=end")),
          "concurrent line ends with one complete record");
    u32 id = 0;
    for (iz i = 9; i < body.len - 4; i++) {
      char c = body[i];
      check(c >= '0' && c <= '9', "concurrent record id is decimal");
      id = id * 10 + (u32)(c - '0');
    }
    check(id < TEST_LOG_THREAD_WRITES && !seen[writer][id],
          "concurrent record appears once with a valid id");
    seen[writer][id] = true;
  }
  check(lines == 2 * TEST_LOG_THREAD_WRITES,
        "every concurrent record is one line");
  for (u32 i = 0; i < TEST_LOG_THREAD_WRITES; i++) {
    check(seen[0][i] && seen[1][i], "both writers emit every record");
  }

  // A record larger than the format buffer keeps only the truncated bytes.
  std::remove(TEST_LOG_PATH);
  slop::log::init(slop::log::Level::Info);
  check(slop::log::add_file_sink(str_from_cstr(TEST_LOG_PATH), 0),
        "truncation sink opens");
  {
    char long_message[4096];
    mem_set(long_message, 'A', (iz)sizeof(long_message));
    LOG_INFO(Host, "{}", std::string_view{long_message, sizeof(long_message)});
  }
  slop::log::shutdown();
  text = read_test_log(arena);
  check(text.len > 0 && text.len < TEST_LOG_TRUNCATED_LIMIT,
        "long record truncates at the buffer");

  std::remove(TEST_LOG_PATH);
}

int main() {
  test_str();
  test_bit_field();
  test_arena();
  test_defer();
  test_path_stem();
  test_guest_window();
  test_guest_window_layout();
  test_guest_window_mirrors();
  test_fastmem_coherence();
  test_bus_fastmem_surface();
  test_memory_map();
  test_gpu_display_start_x();
  test_machine_fastmem_fallback();
#if defined(_WIN32)
  test_guest_window_teardown_releases_reservation();
#endif
  test_sideload_mirror_window();
  test_settings_vsync();
  test_settings_fast_boot();
  test_md5();
  test_known_bios_table();
  test_bios_scan_directory();
  test_fast_boot_options();
  test_machine_lifetime();
  test_bus_cycles();
  test_bus_dram_ctrl();
  test_bus_generation();
  test_cpu_cycles();
  test_machine_cycles();
  test_machine_watch();
  test_machine_deadlines();
  test_machine_run_field();
  test_machine_run_budget();
  test_machine_run_spu();
  test_machine_host_clock();
  test_spu_idle_observable_events();
  test_spu_active_scheduled();
  test_machine_host_audio_spu_irq();
  test_machine_run_dma();
  test_machine_run_watch();
  test_machine_run_immediate();
  test_timer_deadlines();
  test_gpu_deadlines();
  test_machine_scheduled_timer_materialize();
  test_wait_loop_fast_forward();
  test_scheduler_zero_cycle_device_deadlines();
  test_machine_scheduled_timers_differential();
  test_machine_scheduled_gpu_wakes();
  test_machine_scheduled_sio0();
  test_cdrom_deadlines();
  test_machine_scheduled_cdrom();
  test_machine_scheduled_integration();
  test_block_build();
  test_block_differential();
  test_block_memory_differential();
  test_block_opcode_differential();
#if SLOP_ENABLE_JIT
  test_jit_branch_differential();
  test_jit_r0_differential();
  test_jit_hot_threshold();
  test_jit_generation_flush();
  test_debugger_write_invalidates_jit();
  test_jit_span_reclaim_churn();
  test_jit_fastmem_patch();
  test_jit_fastmem_faults();
  test_scratchpad_fastmem();
  test_jit_slow_access_continuation();
  test_jit_many_slow_pcs();
  test_jit_selective_invalidation();
  test_jit_chain_compiles_successor();
  test_jit_chain_interrupt_boundary();
  test_jit_fastmem_single_step();
  test_jit_memory_differential();
  test_jit_unaligned_differential();
  test_jit_isolated_mode();
  test_jit_exception_differential();
  test_jit_overflow_differential();
  test_jit_block_differential();
  test_jit_chain_differential();
  test_jit_wait_loop_differential();
  test_jit_two_way_chain_differential();
  test_jit_helper_chain_differential();
  test_jit_muldiv_differential();
  test_jit_cop0_differential();
  test_jit_mixed_codegen_differential();
  test_bios_block_differential();
#endif
  test_low_ram_block_invalidation();
#if SLOP_ENABLE_JIT
#if SLOP_ENABLE_FASTMEM
  test_jit_low_ram_tracking();
#endif
  test_jit_compiled_block_list_flush();
#endif
  test_cpu_state_differential();
  test_load_delay_modes();
  test_block_entry_interrupt_epc();
  test_block_flush();
  test_block_icache_line_eviction();
  test_dma_write_invalidates_code_cache();
  test_muldiv_cycles();
  test_gte_cycles();
  test_load_completes_on_interrupt();
  test_disc_msf();
  test_disc_cue();
  test_disc_title_serial();
  test_mdec_registers();
  test_mdec_flat_macroblock();
  test_mdec_golden_output();
  test_mdec_incremental_decode();
  test_mdec_dma();
  test_mdec_dma_out_waits();
  test_disc_sector();
  test_disc_position_region();
  test_region_from_exe();
  test_region_from_bios();
  test_cdrom_registers();
  test_cdrom_causes();
  test_cdrom_pickup_delay();
  test_cdrom_inert();
  test_cdrom_commands();
  test_cdrom_seek_location();
  test_cdrom_toc();
  test_cdrom_drive_state();
  test_cdrom_command_edges();
  test_cdrom_getid();
  test_cdrom_read();
  test_cdrom_data_window();
  test_cdrom_xa_filter();
  test_cdrom_xa_decode();
  test_cdrom_xa_signed_filter();
  test_cdrom_xa_burst_consumption();
  test_cdrom_xa_queue_overflow();
  test_cdrom_xa_queue_clear();
  test_cdrom_dma();
  test_cdda_playback();
  test_cdrom_play_report();
  test_spu_cd_audio();
  test_spu_block_differential();
  test_spu_transfer_bulk();
  test_cdrom_cdda_render();
  test_raster_arithmetic();
  test_raster_differential();
  test_file_map();
  test_sio0_registers();
  test_sio0_port_reset_preserves_pad();
  test_memory_card_format();
  test_memory_card_image();
  test_memory_card_protocol();
  test_trace_dev();
  test_rsp_codec();
  test_sockets();
  test_mips_disasm();
  test_agent_protocol();
  test_debug_server_layout();
  test_debug_state_regions();
  test_debug_state_mirrors();
  test_debug_state_buffers();
  test_debug_state_dirty();
  test_debug_state_decode();
  test_debug_state_exclusions();
  test_debug_state_snapshots();
  test_debug_state_passive();
  test_debug_state_integration();
  test_debug_state();
  test_log();
  std::println("slopstation_base: ok");
  return 0;
}
