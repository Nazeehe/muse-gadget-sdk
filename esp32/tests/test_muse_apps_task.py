# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""apps_task, the app task of Muse apps: its services, its supervisor and the order in which an app ends.

tests/muse_apps_task_harness.c runs the real apps_task.c over the real runtime (apps_rt, apps_ui, apps_vm and Lua) and
the real I/O worker (apps_io.c), with the app task, an LVGL task, the worker and the caller as threads: the fake
FreeRTOS of tests/muse_apps_task_fakes.h is made of pthreads there. Its FreeRTOS and ESP-IDF headers are staged as one
line each that includes the fakes, as test_muse_apps_lv.py stages apps_lv.c's. apps_lv is a fake that logs what is done
to the screen and draws every image object from the package's bytes each frame, so a package freed before the layer's
reset is an AddressSanitizer report. AppTaskTest builds it without the console (no cJSON: Task 12's cases and the
worker's); AppTaskStoreTest builds it with the console's launch job and the RAM store (apps_console.c, apps_install.c,
the real cJSON, HARNESS_CONSOLE), for the cases that need them.
What these tests can't show is the board's own: PSRAM, the real LVGL and its timers, the USB console and the stack the
app task really uses; the board check covers the boot, the screens and the memory.
"""

import re
import subprocess
import tempfile
import unittest
from pathlib import Path

import apps_host

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"
APPS = MUSE / "apps"
TESTS = ROOT / "tests"
HARNESS = TESTS / "muse_apps_task_harness.c"
SOURCES = [HARNESS, TESTS / "muse_apps_fake_esp_timer.c", APPS / "apps_task.c", APPS / "apps_io.c", APPS / "apps_alarm.c",
           APPS / "apps_rt.c", APPS / "apps_ui.c", APPS / "apps_vm.c", APPS / "apps_json.c", APPS / "apps_pkg.c",
           APPS / "apps_suggest.c", APPS / "apps_svc.c", APPS / "apps_sound.c", APPS / "apps_vmio.c", APPS / "apps_net.c",
           APPS / "apps_jpeg.c", APPS / "apps_ask.c",
           TESTS / "fake_tjpgd.c"]
CONSOLE_SOURCES = [APPS / "apps_console.c", APPS / "apps_install.c", APPS / "apps_result.c"]

# What apps_task.c and muse_lua_apps.h include of FreeRTOS, ESP-IDF and LVGL: each one is a line that includes the fakes.
FAKE_HEADERS = ["freertos/FreeRTOS.h", "freertos/idf_additions.h", "freertos/queue.h", "freertos/semphr.h",
                "freertos/task.h", "esp_attr.h", "esp_err.h", "esp_heap_caps.h", "esp_log.h", "esp_timer.h", "lvgl.h"]
SDKCONFIG = "#define CONFIG_MUSE_APPS 1\n#define CONFIG_SPIRAM 1\n#define CONFIG_MUSE_APPS_HEAP_MAX_KB 1024\n"


def stage_fakes(directory):
    directory = Path(directory)
    for name in FAKE_HEADERS:
        (directory / name).parent.mkdir(parents=True, exist_ok=True)
        (directory / name).write_text('#include "muse_apps_task_fakes.h"\n')
    (directory / "rom").mkdir(parents=True, exist_ok=True)
    (directory / "rom/tjpgd.h").write_text('#include "fake_tjpgd.h"\n')  # the JPEG decoder's ROM TJpgDec (apps_jpeg.c)
    (directory / "sdkconfig.h").write_text(SDKCONFIG)
    return directory


def build_harness(cls, name, console, defines=()):
    tmp = tempfile.TemporaryDirectory()
    cls.addClassCleanup(tmp.cleanup)
    stage = stage_fakes(Path(tmp.name) / "fake_headers")
    includes = [apps_host.LUA_SRC, APPS, MUSE, stage, TESTS]
    if not console:
        return apps_host.build(name, [*SOURCES, *apps_host.lua_sources()], tmp.name, include_dirs=includes,
                               defines=list(defines))
    cjson = apps_host.cjson_object()  # skips the class, alone, when the cJSON sources aren't here
    return apps_host.build(name, [*SOURCES, *CONSOLE_SOURCES, *apps_host.lua_sources()], tmp.name,
                           include_dirs=[*includes, apps_host.CJSON_DIR], defines=["HARNESS_CONSOLE", *defines],
                           objects=[cjson])


class HarnessCase(unittest.TestCase):
    harness = None

    def run_case(self, case, timeout=120, aborts=False):
        """Runs one case of the harness: it must exit 0, or, for a case that is about an assert, end the process (aborts=True)."""
        try:
            done = apps_host.run(self.harness, case, timeout=timeout)
        except subprocess.TimeoutExpired:
            self.fail(f"{case} took more than {timeout} s")
        if aborts:
            self.assertNotEqual(done.returncode, 0, f"{case} ran to its end: {done.stdout[-3000:]}{done.stderr[-12000:]}")
        else:
            self.assertEqual(done.returncode, 0, done.stdout[-3000:] + done.stderr[-12000:])
        return done


class AppTaskTest(HarnessCase):
    """Task 12's cases and the I/O worker's, without the console: no cJSON needed, so they never skip for want of it."""

    @classmethod
    def setUpClass(cls):
        cls.harness = build_harness(cls, "muse_apps_task_harness", console=False)

    # ---- The brief's ----

    def test_the_task_and_its_queue(self):
        self.run_case("task_shape")

    def test_a_run_and_its_status(self):
        self.run_case("run_and_status")

    def test_compile_checks_every_file_and_runs_nothing(self):
        self.run_case("compile_checks_every_file")

    def test_overflow_warnings(self):  # run step 7, D1, C9
        self.run_case("overflow_warnings")

    def test_a_voice_turn_hides_the_app_and_brings_it_back(self):  # C11
        self.run_case("a_voice_turn_hides_the_app")

    def test_the_launcher_lists_the_running_app(self):  # F1: the app that runs, where no store lists it
        self.run_case("the_launcher_lists_the_running_app")

    # ---- Launcher carousel Task 6a: a pick holds the launcher until the app's first frame ----

    def test_launch_holds_the_launcher_until_the_first_frame(self):  # the layer fronted under it; closed at the first pass in front
        self.run_case("launch_holds_the_launcher_until_the_first_frame")

    def test_picking_the_running_app(self):  # nothing launched; the launcher closes at the next pass with the layer in front
        self.run_case("picking_the_running_app")

    def test_a_failed_start_closes_the_launcher(self):  # no app (the back), and a crash in start() (its card, in the same frame)
        self.run_case("a_failed_start_closes_the_launcher")

    def test_a_voice_turn_ends_the_hold(self):  # the turn's hide_cards
        self.run_case("a_voice_turn_ends_the_hold")

    def test_the_app_tasks_memory_refusal_retries_once(self):  # fix round 1 (I1): the run's own admission, as the worker's
        self.run_case("the_app_tasks_memory_refusal_retries_once")

    def test_the_dark_leaves_a_holding_launcher(self):  # final review I1: a hold isn't the dark's to end; one shown while dark closes
        self.run_case("the_dark_leaves_a_holding_launcher")

    # ---- The vm module on the app task (connected apps Task 3; tests/test_muse_apps_vmio.py has the module's own) ----

    def test_vm_images_go_after_the_reset(self):  # P16: a freed one after the pass that lets go of it; at the end, after the reset
        self.run_case("vm_images_go_after_the_reset")

    def test_vm_images_park_when_the_reset_is_late(self):  # P16: parked with the package, freed by free_parked after the reset
        self.run_case("vm_images_park_when_the_reset_is_late")

    def test_a_vm_result_for_an_ended_app_is_dropped(self):  # Review Focus 1: freed by its generation, never run
        self.run_case("vm_result_for_an_ended_app_is_dropped")

    def test_an_ask_comes_back_by_its_event(self):  # Task 4 (P29): APPS_EV_ASK_DONE, no wait; the line, then the callback
        self.run_case("an_ask_comes_back_by_its_event")

    def test_an_ask_result_for_an_ended_app_is_dropped(self):  # Review Focus 1: freed, never run
        self.run_case("ask_result_for_an_ended_app_is_dropped")

    def test_vm_watches_pause_behind_or_dark(self):  # Review Focus 4: the app task's own "in front and lit"
        self.run_case("vm_watch_pauses_behind_or_dark", timeout=180)

    # ---- The rulings' ----

    def test_stop_tears_down_in_the_rulings_order(self):  # the teardown order (Task 11's ruling)
        self.run_case("stop_tears_down_in_order")

    def test_a_reset_that_comes_late_parks_the_images(self):  # the reset's invariants: the ack's timeout
        self.run_case("a_late_reset_parks_the_images")

    def test_plain_state_is_in_psram(self):  # I2: the app task's, the LVGL task's and the worker's plain state off internal RAM
        # What one task alone, or one under a lock, touches with plain loads and stores is in PSRAM (EXT_RAM_BSS_ATTR); what is
        # atomic or a lock stays internal (no read-modify-write atomics on PSRAM on the S3).
        for path, plain, internal in ((APPS / "apps_task.c", ("T", "L"), ("s_rec_lock_buf", "s_launcher_wanted", "s_covering")),
                                      (APPS / "apps_io.c", ("s_ops",), ("s_lock_buf", "s_ops_nudged"))):
            source = path.read_text()
            self.assertIn('#include "esp_attr.h"', source, path.name)
            for name in plain:
                with self.subTest(path.name, name=name):
                    # A struct's name is on its closing line: each "static EXT_RAM_BSS_ATTR struct {" up to the next "\n} ".
                    structs = [source[i:source.index("\n} ", i) + 3 + len(name) + 1]
                               for i in range(len(source)) if source.startswith("\nstatic EXT_RAM_BSS_ATTR struct {\n", i)]
                    placed = any(s.endswith(f"\n}} {name};") for s in structs) or re.search(
                        rf"(?m)^static EXT_RAM_BSS_ATTR [^\n]*\b{name}\b", source) is not None
                    self.assertTrue(placed, f"{name}: PSRAM")
            for name in internal:
                with self.subTest(path.name, name=name):
                    self.assertRegex(source, rf"(?m)^static [^\n]*\b{name}\b", name)
                    self.assertNotRegex(source, rf"(?m)^static [^\n]*EXT_RAM_BSS_ATTR[^\n]*\b{name}\b", f"{name} stays internal")

    def test_a_new_app_is_published_after_the_old_ones_reset(self):  # the reset's invariants
        self.run_case("a_new_run_replaces_the_app")

    def test_a_run_is_admitted_once_the_app_it_replaces_has_gone(self):  # C1: an update of the running app, admitted after its old copy
        self.run_case("a_run_is_admitted_once_the_app_it_replaces_has_gone")

    def test_the_footprint_has_the_heap_once_start_returns(self):  # fix 1 F: refreshed when start() returns, not at the settle's end
        self.run_case("the_footprint_has_the_heap_once_start_returns")

    def test_the_boot_mount_waits_for_the_links_registration(self):  # I2: the registration's reply wakes the task; starting until mounted
        self.run_case("the_boot_mount_waits_for_the_links_registration")

    def test_the_boot_mount_starts_at_the_deadline(self):  # I2: 20 s after boot with no word from the Link
        self.run_case("the_boot_mount_starts_at_the_deadline")

    def test_the_boot_mount_starts_at_once_when_the_link_wont_come_up(self):  # I2: no Wi-Fi, no pairing, no connection
        self.run_case("the_boot_mount_starts_at_once_when_the_link_wont_come_up")

    def test_a_word_from_the_link_before_the_task_starts_is_kept(self):  # I2
        self.run_case("a_word_before_the_task_starts_is_kept")

    def test_a_crash_in_start_is_contained(self):  # crash containment follows the teardown order
        self.run_case("a_crash_in_start_is_contained")

    def test_a_crash_in_a_callback_is_contained(self):
        self.run_case("a_crash_in_a_callback_is_contained")

    def test_a_crash_at_main_luas_top_level_is_contained(self):  # Task 8's F2: a CRASHED runtime from apps_rt_new
        self.run_case("a_crash_at_the_top_level_is_contained")

    def test_a_main_that_does_not_compile(self):
        self.run_case("a_main_that_does_not_compile_fails_the_run")

    def test_a_hung_call_is_abandoned_and_calls_fail_fast(self):  # C7, the supervisor's 3000 ms rule
        self.run_case("a_hung_call_is_abandoned")

    def test_the_poll_applies_when_a_call_ends(self):  # perf plan Task 4, ruling P12: held back by a call, the 4th frame, hung
        self.run_case("the_poll_applies_when_a_call_ends")

    def test_the_poll_is_on_for_an_app_in_front(self):  # perf plan Task 4, ruling P12: off when dark or ended
        self.run_case("the_poll_is_on_for_an_app_in_front")

    def test_the_tick_and_the_poll_share_one_apply_step(self):  # perf plan Task 4 (PF1 a, ruling P12)
        # call_finish clears in_call, then counts the call (committed): the apply step reads committed first, so a call it sees ended it
        # sees out of its call. frame_tick's muse_apps_ui_tick and the poll's timer run the same step: no apply while the app is hung,
        # committed read before in_call, a skip asked for in a call and a pass out of one, and the launcher's hold ended by a pass with
        # the layer in front. muse_apps_ui_build hands it on; the tick turns the poll on or off, and the supervisor off when it's dark.
        from test_muse_apps_wiring import c_function, strip_c_comments
        source = strip_c_comments((APPS / "apps_task.c").read_text())
        finish = c_function(source, "static void call_finish(void) {")
        self.assertLess(finish.index("atomic_store(&s_rec->in_call, 0);"),
                        finish.index("atomic_store(&s_rec->committed, atomic_load(&s_rec->committed) + 1);"))
        step = c_function(source, "static void apply_step(bool frame) {")
        self.assertLess(step.index("atomic_load(&s_rec->hung)"), step.index("apps_lv_apply("))
        self.assertLess(step.index("atomic_load(&s_rec->committed)"), step.index("atomic_load(&s_rec->in_call)"))
        self.assertLess(step.index("apps_lv_apply(true)"), step.index("apps_lv_apply(false)"))
        self.assertLess(step.index("apps_lv_apply(false)"), step.index("end_hold();"))
        self.assertIn("apply_step(false);", c_function(source, "static void poll_step(void) {"))
        tick = c_function(source, "bool muse_apps_ui_tick(void) {")
        self.assertIn("apply_step(true);", tick)
        self.assertIn("apps_lv_poll(", tick)
        self.assertNotIn("apps_lv_apply(", tick)
        self.assertIn("apps_lv_poll(false);", c_function(source, "void muse_apps_ui_supervise(void) {"))
        self.assertEqual(len(re.findall(r"\bapps_lv_apply\(", source)), 2, "apps_lv_apply is called from apply_step alone")
        self.assertIn("apps_lv_set_poll_cb(poll_step);", c_function(source, "void muse_apps_ui_build(lv_obj_t *screen) {"))
        self.assertNotIn("apps_lv_set_retry_cb", source)

    def test_a_stop_that_hangs_is_abandoned(self):
        self.run_case("a_hung_stop_is_abandoned")

    def test_a_launch_never_waits(self):  # C5
        self.run_case("a_launch_never_waits")

    def test_the_layout_waits_for_the_screen_with_a_bound(self):  # C8
        self.run_case("the_layout_waits_for_the_screen")

    def test_a_right_swipe_ends_the_app(self):  # the close callback (and the knob's step right): hide(), stop(), torn down
        self.run_case("a_right_swipe_ends_the_app")

    def test_a_right_swipe_backgrounds_an_app_that_asks(self):  # the background permission: hide() only, nothing torn down
        self.run_case("a_right_swipe_backgrounds_an_app_that_asks")

    def test_an_answer_after_the_caller_gave_up_writes_nothing(self):  # C7: every wait bounded
        self.run_case("a_late_answer_writes_nothing")

    def test_touches_past_a_full_queue_are_counted(self):
        self.run_case("touches_past_a_full_queue_are_counted")

    def test_a_touch_on_an_ended_apps_object_never_reaches_the_new_app(self):  # M2: dropped while a reset is outstanding
        self.run_case("a_touch_on_an_ended_apps_object_never_reaches_the_new_app")

    # ---- Fix round 1 ----

    def test_parking_is_bounded_to_one_package(self):  # F1
        self.run_case("parking_is_bounded")

    def test_a_replace_whose_stop_hangs_drops_the_run(self):  # F2
        self.run_case("a_replace_whose_stop_hangs_drops_the_run")

    def test_a_back_request_in_the_turns_last_frame_gets_no_show(self):  # F5 (a)
        self.run_case("a_back_request_in_the_turns_last_frame")

    def test_a_front_asked_during_a_turn_waits_for_the_table(self):  # F5 (b)
        self.run_case("a_front_asked_during_a_turn_waits_for_the_table")

    def test_a_new_app_drops_an_old_crash_card(self):  # F6
        self.run_case("a_new_app_drops_an_old_crash_card")

    def test_a_new_app_drops_an_old_hung_card(self):  # F6, the supervisor's card
        self.run_case("a_new_app_drops_an_old_hung_card")

    def test_cpu_pct_follows_idle_time(self):  # F9, T9 (1)
        self.run_case("cpu_pct_follows_idle_time")

    def test_a_snapshot_is_not_the_calls_time(self):  # Task 25: the drawing's time is left out of the worst call and cpu_pct
        self.run_case("a_snapshot_is_not_the_calls_time")

    def test_a_snapshot_is_not_hung_time(self):  # ledger 69a: nor the supervisor's 3000 ms
        self.run_case("a_snapshot_is_not_hung_time")

    def test_the_snapshot_is_offered_every_frame(self):  # Task 25, E9: the supervisor offers it, dark frames included
        self.run_case("the_snapshot_is_offered_every_frame")

    def test_the_touch_target_is_the_app_on_the_layer(self):  # app.control tap and drag: the id with its gen, under the names lock
        self.run_case("the_touch_target_is_the_app_on_the_layer")

    def test_a_hung_app_is_no_touch_target(self):  # app.control tap and drag: HUNG, and its gen not alive
        self.run_case("a_hung_app_is_no_touch_target")

    def test_touch_events_go_through_the_tag(self):  # app.control tap and drag: tagged before posting, the swipe told, offered every frame
        self.run_case("touch_events_go_through_the_tag")

    def test_dropped_is_read_with_its_base(self):  # F10
        self.run_case("dropped_is_read_with_its_base")

    def test_a_front_asked_during_a_turn_comes_after_it(self):  # T1, C11's want_front
        self.run_case("a_front_asked_during_a_turn_comes_after_it")

    def test_a_card_waits_for_the_turn_to_end(self):  # T9 (2)
        self.run_case("a_card_waits_for_the_turn_to_end")

    def test_a_turn_after_the_app_ended_fronts_nothing(self):  # T9 (3)
        self.run_case("a_turn_after_the_app_ended_fronts_nothing")

    def test_stop_reports_why_it_failed(self):  # F3
        self.run_case("stop_reports_failure")

    def test_the_tick_says_when_the_apps_cover(self):  # T9 (1), F7
        self.run_case("the_tick_says_when_the_apps_cover")

    # ---- Fix round 2 ----

    def test_a_turn_during_a_new_apps_load_fronts_nothing(self):  # N1
        self.run_case("a_turn_during_a_new_apps_load_fronts_nothing")

    # ---- Games Task 3: app sound ----

    def test_sounds_end_before_the_package_goes(self):  # the clip-lifetime guarantee, at every end of the app
        self.run_case("sounds_end_before_the_package_goes")

    def test_a_hung_apps_sounds_end_before_its_package_goes(self):  # no stop(), no crash: end_app alone ends them
        self.run_case("a_hung_apps_sounds_end_before_its_package_goes")

    def test_a_front_launch_plays_from_start(self):  # an app launched in front starts shown; one behind plays nothing
        self.run_case("a_front_launch_plays_from_start")

    def test_a_front_launch_hidden_before_its_show_is_behind(self):  # its sounds are cut and hide() runs (N1's shape, in front)
        self.run_case("a_front_launch_hidden_before_its_show_is_behind")

    # ---- Task 13 ----

    def test_a_turn_brings_back_the_app_that_was_in_front(self):  # Task 12's last review
        self.run_case("a_turn_brings_back_the_app_that_was_in_front")

    def test_a_message_gets_its_reply(self):  # apps_task_message
        self.run_case("a_message_gets_its_reply")

    def test_run_for_send_is_by_id_behind_and_bounded(self):  # app.send's launch: a resident app stays, a stopped one starts behind
        self.run_case("run_for_send_is_by_id_behind_and_bounded")

    def test_a_message_after_its_caller_gave_up(self):
        self.run_case("a_message_after_its_caller_gave_up")

    def test_the_io_worker_runs_jobs_in_order(self):  # apps_io: made on demand, parked when idle, deleted by the next submit
        self.run_case("io_runs_jobs_in_order")

    def test_the_io_worker_refuses_when_its_queue_is_full_or_none_can_be_made(self):  # apps_io's admission
        self.run_case("io_refuses_when_full_or_unmade")

    # ---- Task 20's fix round 2 (R1: the worker's stack is in PSRAM; it replaced Task 13's internal-RAM admission) ----

    def test_the_io_worker_takes_jobs_whatever_internal_ram_says(self):
        self.run_case("io_takes_jobs_whatever_internal_ram_says")

    def test_a_worker_on_its_way_to_park_is_never_deleted(self):  # only a worker that has suspended itself is deleted
        self.run_case("a_worker_on_its_way_to_park_is_never_deleted")

    # ---- Task 13's fix round 1 ----

    def test_the_io_worker_takes_a_job_that_came_as_it_timed_out(self):  # T3: the lost-wakeup guard
        self.run_case("io_takes_a_job_that_came_as_it_timed_out")

    def test_an_echo_waits_outside_the_call(self):  # F3: a print only queues; the drain comes after the call
        self.run_case("an_echo_waits_outside_the_call")

    # ---- Task 16: timers and the duty cycle on the loop ----

    def test_timers_run_on_the_app_task_and_the_loop_wakes_for_them(self):
        self.run_case("timers_run_on_the_app_task")

    def test_a_hung_timer_callback_is_abandoned(self):  # each callback is bracketed for the supervisor
        self.run_case("a_hung_timer_callback_is_abandoned")

    def test_timers_that_are_due_never_make_the_loop_spin(self):  # a wait of a tick at least, or the idle task starves
        self.run_case("due_timers_never_make_the_loop_spin")

    def test_dark_pauses_the_timers_and_the_wake_runs_each_once(self):
        self.run_case("dark_pauses_the_timers_and_the_wake_runs_each_once")

    def test_a_timer_error_crashes_the_app_and_shows_the_card(self):
        self.run_case("a_timer_error_crashes_the_app_and_shows_the_card")

    def test_the_duty_cycle_warns_the_status_then_kills(self):
        self.run_case("the_duty_cycle_warns_the_status_then_kills")

    # ---- Task 16, fix round 1 ----

    def test_a_lone_timer_far_away_does_not_make_the_loop_wait_longer_than_a_second(self):  # H, C22
        self.run_case("a_lone_far_timer_never_makes_the_loop_wait_long")

    def test_a_far_timer_does_not_delay_the_answer_of_a_run_that_settles(self):  # H
        self.run_case("a_far_timer_does_not_delay_a_settle")

    def test_a_timer_due_within_a_tick_is_waited_for_and_not_spun_on(self):  # G
        self.run_case("a_timer_due_within_a_tick_is_waited_for_not_spun_on")

    def test_the_wake_runs_the_overdue_timers_at_once(self):  # R: the supervisor posts a no-op event at the dark-to-lit edge
        self.run_case("the_wake_runs_the_overdue_timers_at_once")

    def test_a_throttle_warning_raised_by_a_pass_joins_the_launch_warnings(self):  # K, and the pass that makes no call
        self.run_case("a_throttle_warning_from_a_pass_joins_the_launch_warnings")

    def test_cpu_pct_and_the_duty_cycle_count_the_same_time(self):  # B: one booking, read twice
        self.run_case("cpu_pct_and_the_duty_cycle_agree")

    # ---- Task 17: the system's alarms, told by the loop ----

    def test_an_alarm_of_the_running_app_fronts_it_and_calls_alarm(self):  # the esp_timer task marks, rings, wakes and posts
        self.run_case("an_alarm_of_the_running_app_fronts_it_and_calls_it")

    def test_an_alarms_delivery_does_not_depend_on_the_post(self):  # C22, J: any event's round delivers it, not only a timeout's
        self.run_case("a_delivery_does_not_depend_on_the_post")

    def test_a_firing_with_no_post_and_no_event_is_told_when_the_loops_second_ends(self):  # C22: the wait's end delivers too
        self.run_case("a_firing_with_no_post_and_no_event_is_told_when_the_loops_second_ends")

    def test_an_alarm_is_not_posted_to_a_queue_that_is_full_to_the_requests_room_and_is_told_later(self):  # C22, M, R
        self.run_case("an_alarm_posted_to_a_full_queue_is_told")

    def test_a_flood_of_firings_posts_one_event_and_leaves_room_for_requests(self):  # R
        self.run_case("a_flood_of_firings_posts_one_event_and_leaves_room_for_requests")

    def test_alarms_are_told_in_the_order_they_fired(self):
        self.run_case("alarms_are_told_in_the_order_they_fired")

    def test_an_alarm_during_a_voice_turn_fronts_the_app_after_it(self):  # C11
        self.run_case("an_alarm_during_a_voice_turn_fronts_the_app_after_it")

    def test_an_alarm_is_told_while_the_screen_sleeps(self):
        self.run_case("an_alarm_is_told_while_the_screen_sleeps")

    def test_a_crash_in_alarm_ends_the_ring(self):
        self.run_case("a_crash_in_alarm_ends_the_ring")

    def test_an_alarm_cancelled_between_the_copy_and_the_take_is_not_told(self):  # the same alarm is never told twice
        self.run_case("an_alarm_cancelled_before_it_is_taken_is_not_told")

    def test_a_run_for_alarms_that_are_gone_replaces_nothing(self):  # D: the app task asks too, before it replaces the app that runs
        self.run_case("a_run_for_alarms_that_are_gone_replaces_nothing")

    # ---- Task 18: sys and the store on the app task, and the worker's ops ----

    def test_sys_exit_ends_the_app_after_the_callback(self):  # C10: the callback runs to its end, its reply is given, stop() runs
        self.run_case("sys_exit_ends_the_app_after_the_callback")

    def test_sys_exit_in_a_timer_runs_no_other_callback(self):  # one timer a round, and the app is gone after the first
        self.run_case("sys_exit_in_a_timer_runs_no_other_callback")

    def test_sys_exit_before_the_run_settles_fails_the_run(self):  # top level (never started) and start() (stop() follows)
        self.run_case("sys_exit_before_the_run_settles_fails_the_run")

    def test_keep_awake_pokes_the_idle_timer_while_the_app_is_in_front(self):  # at most once a second; not behind; off at the end
        self.run_case("keep_awake_pokes_the_idle_timer_while_in_front")

    def test_sys_show_asks_for_the_front(self):  # C11
        self.run_case("sys_show_asks_for_the_front")

    def test_the_store_is_saved_through_the_worker_two_seconds_after_the_last_change(self):  # X11, the strict debounce
        self.run_case("the_store_is_saved_through_the_worker_two_seconds_after_the_last_change")

    def test_the_loop_wakes_for_the_store_save(self):  # the loop's wait ends at the save's time, not a round later
        self.run_case("the_loop_wakes_for_the_store_save")

    def test_a_stop_saves_and_the_next_run_reads_it_though_the_save_waits_in_the_ring(self):  # the ops' order: load after save
        self.run_case("a_stop_saves_and_the_next_run_reads_it_though_the_save_waits_in_the_ring")

    def test_sys_exit_saves_the_store(self):
        self.run_case("sys_exit_saves_the_store")

    def test_a_save_the_worker_refuses_is_kept_and_offered_every_two_seconds(self):  # P1: kept in PSRAM, offered again by the loop
        self.run_case("a_save_the_worker_refuses_is_kept_and_offered_every_two_seconds")

    def test_a_final_save_the_worker_refuses_is_kept_and_a_restart_reads_it(self):  # P1: never lost to a transient refusal
        self.run_case("a_final_save_the_worker_refuses_is_kept_and_a_restart_reads_it")

    def test_a_writer_that_never_pauses_is_saved_at_ten_seconds(self):  # P2: the debounce's maximum wait, at the loop
        self.run_case("a_writer_that_never_pauses_is_saved_at_ten_seconds")

    def test_a_store_load_that_waits_polls_in_whole_ticks(self):  # A: the 100 Hz class runs it too
        self.run_case("a_store_load_that_waits_polls_in_whole_ticks")

    def test_a_job_that_runs_a_store_app_does_not_wait_for_its_load(self):  # T: the deadlock guard of the plain build
        self.run_case("a_job_that_runs_a_store_app_does_not_wait_for_its_load")

    def test_the_wait_for_the_stores_load_is_not_charged_to_the_app(self):  # M: the supervisor counts from the end of the load
        self.run_case("the_wait_for_the_stores_load_is_not_charged_to_the_app")

    def test_every_event_name_of_the_harness_is_tied_to_its_enum_value(self):  # Q
        source = HARNESS.read_text()
        table = re.search(r"EVENT_NAMES\[\] = \{(.*?)\n\};", source, re.S).group(1)
        enum = re.search(r"typedef enum \{(.*?)\} apps_event_type_t;", (APPS / "apps_task.h").read_text(), re.S).group(1)
        names = re.findall(r"^\s*(APPS_EV_\w+)", enum, re.M)
        self.assertGreaterEqual(len(names), 10)
        for name in names:
            self.assertRegex(table, rf'\[{name}\] = "{name[len("APPS_EV_"):]}"', f"{name} has no designated entry in EVENT_NAMES")
        self.assertIn(f'_Static_assert(ARRAY_LEN(EVENT_NAMES) == {names[-1]} + 1, "a name for each event");', source)

    def test_a_store_that_cannot_be_read_refuses_the_launch(self):  # never an app with an empty store over the real one
        self.run_case("a_store_that_cannot_be_read_refuses_the_launch")

    def test_a_load_the_worker_cannot_serve_refuses_the_launch_after_a_second(self):  # every wait bounded; the request is the worker's
        self.run_case("a_load_the_worker_cannot_serve_refuses_the_launch_after_a_second")

    def test_the_io_worker_runs_ops_in_order_between_jobs(self):
        self.run_case("io_ops_run_in_order_between_jobs")

    def test_a_job_of_the_worker_that_waits_runs_the_ops_as_it_looks(self):  # a launch's load of the store would deadlock without it
        self.run_case("io_ops_run_while_a_job_that_waits_assists")

    def test_the_io_workers_ops_are_bounded(self):
        self.run_case("io_ops_are_bounded")

    def test_an_op_with_no_worker_and_no_room_for_one_is_refused(self):  # nothing could ever run it
        self.run_case("io_op_with_no_worker_and_no_room_is_refused")

    def test_an_op_for_a_worker_that_runs_waits_for_its_job_when_the_nudge_is_refused(self):
        self.run_case("io_op_for_a_worker_that_runs_waits_for_its_job")

    def test_an_op_from_a_task_that_is_not_the_app_task_asserts(self):  # D: apps_io_submit_op is the app task's
        done = self.run_case("io_op_from_another_task_asserts", aborts=True)
        self.assertIn("apps_io_submit_op", done.stderr, "the process ended, but not on the assert")
        self.assertNotIn("FAIL line", done.stderr)
        self.assertNotIn("the submit came back", done.stderr)

    def test_the_idle_line_of_a_worker_that_ran_only_ops_is_debug(self):  # N: a save every 2 s makes a worker and says it goes
        self.run_case("the_idle_line_of_a_worker_that_ran_only_ops_is_debug")

    # ---- Task 20: the store's mode, the quarantine's marker, the values on flash, the alarms' records, the brief ----

    def test_the_launcher_says_loading_until_the_store_is_mounted(self):  # and is shown again with the mount's list
        self.run_case("the_launcher_says_loading_until_the_store_is_mounted")

    def test_a_launch_marks_the_quarantine_and_every_end_clears_it(self):  # a stop, a crash, no app; only a reset leaves it
        self.run_case("a_launch_marks_the_quarantine_and_every_end_clears_it")

    def test_the_brief_names_the_loaded_app(self):  # the heartbeat's apps=<id>/<state> lua=<KB>K
        self.run_case("the_brief_names_the_loaded_app")

    def test_a_full_apps_nvs_is_said_once_a_streak(self):  # in a log line and the app's log
        self.run_case("a_full_apps_nvs_is_said_once_a_streak")

    def test_the_alarms_records_follow_the_table_on_flash(self):  # 1 s after the first mark; nothing in RAM mode
        self.run_case("the_alarms_records_follow_the_table_on_flash")

    # ---- Task 20, fix round 1 ----

    def test_the_store_is_mounted_first_and_ticked_every_round(self):  # V: the first op finds the mount done
        self.run_case("the_store_is_mounted_first_and_ticked_every_round")

    def test_a_list_change_survives_a_frame_without_the_names(self):  # R
        self.run_case("a_list_change_survives_a_frame_without_the_names")

    def test_handed_over_records_are_armed_again_when_the_clock_comes(self):  # P1, with the real alarm table
        self.run_case("handed_over_records_are_armed_again_when_the_clock_comes")

    def test_a_budget_cut_off_drops_the_records(self):  # I: through apps_alarm_take_cancelled
        self.run_case("a_budget_cut_off_drops_the_records")

    def test_a_save_the_budget_holds_back_is_said_and_written_at_the_end(self):  # P3: once a streak, in the app's log; the end writes
        self.run_case("a_save_the_budget_holds_back_is_said_and_written_at_the_end")

    def test_each_apps_failure_is_said_in_its_own_log(self):  # K
        self.run_case("each_apps_failure_is_said_in_its_own_log")

    def test_every_case_of_the_harness_has_a_test(self):
        cases = set(re.findall(r'^\s*\{"(\w+)", \w+\},$', HARNESS.read_text(), re.M))
        tested = set(re.findall(r'self\.run_case\("(\w+)"', Path(__file__).read_text()))
        self.assertTrue(cases, "no cases found in the harness")
        self.assertEqual(sorted(cases - tested), [], "harness cases no test runs")
        self.assertEqual(sorted(tested - cases), [], "tests that run a case the harness doesn't have")


class AppTaskBenchTest(HarnessCase):
    """The harness built as a MUSE_BENCH build is (CONFIG_MUSE_BENCH): the app task's part of the bench's apply summary (perf plan
    Task 2), the calls that ended and the dump's hold of the UI lock."""

    @classmethod
    def setUpClass(cls):
        cls.harness = build_harness(cls, "muse_apps_task_harness_bench", console=False, defines=["CONFIG_MUSE_BENCH=1"])

    def test_the_tick_hands_on_the_calls_and_the_dump_its_hold(self):
        self.run_case("bench_counts_calls_and_times_the_dump")

    def test_the_summary_is_handed_on_from_frame_tick_alone(self):
        # Review Focus 1: apps_lv prints the summary from apps_lv_bench_tick, which only muse_apps_ui_tick calls, whatever the hang
        # (the hung app's second still ends), and muse_apps_ui_tick is frame_tick's.
        from test_muse_apps_lv import function_owner
        from test_muse_apps_wiring import c_function, open_conditions, strip_c_comments
        source = strip_c_comments((APPS / "apps_task.c").read_text())
        owner = function_owner(source)
        calls = [m.start() for m in re.finditer(r"\bapps_lv_bench_tick\(", source)]
        self.assertEqual([owner(i) for i in calls], ["muse_apps_ui_tick"])
        self.assertEqual(open_conditions(source, calls[0]), ["if CONFIG_MUSE_BENCH"])
        tick = c_function(source, "bool muse_apps_ui_tick(void) {")
        self.assertGreater(tick.index("apps_lv_bench_tick(s_calls_ended);"), tick.index("apply_step(true);"))
        self.assertIn('#include "sdkconfig.h"', source)
        ui = strip_c_comments((MUSE / "muse_ui.c").read_text())
        self.assertIn("muse_apps_ui_tick()", c_function(ui, "static void frame_tick(lv_timer_t *timer)"))
        # The count is the app task's alone (one writer, read on the LVGL task), in PSRAM; the dump's hold is timed with the lock
        # held, and handed over before it is let go.
        self.assertIn("static EXT_RAM_BSS_ATTR volatile uint32_t s_calls_ended;", source)
        self.assertEqual([owner(m.start()) for m in re.finditer(r"\bs_calls_ended\+\+", source)], ["call_finish"])
        dump = c_function(source, "static size_t dump_timed(")
        self.assertLess(dump.index("apps_port_ui_lock()"), dump.index("apps_ui_dump_held("))
        self.assertLess(dump.index("apps_lv_bench_dump_hold("), dump.index("apps_port_ui_unlock()"))
        self.assertNotRegex(dump, r"ESP_LOG|printf")
        for name in ("s_calls_ended", "dump_timed", "apps_lv_bench_dump_hold", "esp_timer.h", "s_call_kind", "s_poll_held",
                     "apps_lv_bench_call_ended", "apps_lv_bench_forced", "muse_apps_bench_poll"):
            for m in re.finditer(re.escape(name), source):
                with self.subTest(name=name, at=m.start()):
                    self.assertIn("if CONFIG_MUSE_BENCH", open_conditions(source, m.start()))

    def test_calls_are_told_by_kind_a_forced_pass_is_noted_and_the_poll_can_be_held_off(self):
        # Fix round 1 (ruling P15): the slow frame's ended=, the summary's forced= and the bench's '>apply poll on|off'.
        self.run_case("bench_tells_call_kinds_forced_passes_and_holds_the_poll")
        from test_muse_apps_lv import function_owner
        from test_muse_apps_wiring import c_function, open_conditions, strip_c_comments
        source = strip_c_comments((APPS / "apps_task.c").read_text())
        owner = function_owner(source)
        # The kind is the app task's (one writer), set just before the call begins, told and put back to "other" when it ends.
        self.assertIn("static EXT_RAM_BSS_ATTR uint8_t s_call_kind;", source)
        self.assertEqual([owner(m.start()) for m in re.finditer(r"\bapps_lv_bench_call_ended\(", source)], ["call_finish"])
        finish = c_function(source, "static void call_finish(void) {")
        self.assertLess(finish.index("atomic_store(&s_rec->in_call, 0);"), finish.index("apps_lv_bench_call_ended(s_call_kind);"))
        self.assertLess(finish.index("apps_lv_bench_call_ended(s_call_kind);"), finish.index("s_call_kind = APPS_LV_CALL_OTHER;"))
        kinds = {m.group(1): owner(m.start()) for m in re.finditer(r"call_kind\((APPS_LV_CALL_\w+)\);\s*call_begin\(\);", source)}
        self.assertEqual(kinds, {"APPS_LV_CALL_EVENT": "handle", "APPS_LV_CALL_TIMER": "run_timers"})
        # A forced pass is noted on the LVGL task, only when the pass that was forced ran.
        self.assertEqual([owner(m.start()) for m in re.finditer(r"\bapps_lv_bench_forced\(", source)], ["apply_step"])
        step = c_function(source, "static void apply_step(bool frame) {")
        self.assertLess(step.index("if (apps_lv_apply(false)) {"), step.index("apps_lv_bench_forced();"))
        # The switch: held off, the poll's step returns and the tick turns the poll off; the flag in PSRAM.
        self.assertIn("static EXT_RAM_BSS_ATTR atomic_bool s_poll_held;", source)
        self.assertIn("atomic_load(&s_poll_held)", c_function(source, "static void poll_step(void) {"))
        self.assertIn("poll = poll && !atomic_load(&s_poll_held);", c_function(source, "bool muse_apps_ui_tick(void) {"))
        header = strip_c_comments((MUSE / "muse_lua_apps.h").read_text())
        self.assertEqual(open_conditions(header, header.index("void muse_apps_bench_poll(bool on);")),
                         ["if CONFIG_MUSE_APPS", "if CONFIG_MUSE_BENCH"])


class AppTaskTickTest(HarnessCase):
    """The loop's waits on a build whose tick is 10 ms (CONFIG_FREERTOS_HZ=100, ESP-IDF's default: the board's is 1000), where a
    wait of 1 to 9 ms is no tick at all (pdMS_TO_TICKS rounds down) and the loop must still wait."""

    @classmethod
    def setUpClass(cls):
        cls.harness = build_harness(cls, "muse_apps_task_harness_100hz", console=False, defines=["MUSE_FAKE_TICK_HZ=100"])

    def test_timers_that_are_due_never_make_the_loop_spin_at_100_hz(self):
        self.run_case("due_timers_never_make_the_loop_spin")

    def test_a_timer_due_within_a_tick_is_waited_for_at_100_hz(self):
        self.run_case("a_timer_due_within_a_tick_is_waited_for_not_spun_on")

    def test_timers_run_on_the_app_task_at_100_hz(self):
        self.run_case("timers_run_on_the_app_task")

    def test_a_store_load_that_waits_polls_in_whole_ticks_at_100_hz(self):  # A: 5 ms is no tick here, and a delay of none is a spin
        self.run_case("a_store_load_that_waits_polls_in_whole_ticks")


class AppTaskStoreTest(HarnessCase):
    """The cases that need the console's launch job and the RAM store: the harness built with them and the real cJSON
    (HARNESS_CONSOLE). The class skips, alone, when the cJSON sources aren't here."""

    @classmethod
    def setUpClass(cls):
        cls.harness = build_harness(cls, "muse_apps_task_store_harness", console=True)

    # ---- Connected apps Task 3, fix round 1 (R3b) ----

    def test_app_install_while_a_watch_polls(self):  # the app's reads yield: the install's read waits for the watch's, and succeeds
        self.run_case("app_install_while_a_watch_polls")

    # ---- Task 13's pre-review fix ----

    def test_a_pick_runs_a_stored_app_that_stopped(self):  # P2: the launcher lists it; the worker runs it
        self.run_case("a_pick_runs_a_stored_app_that_stopped")

    def test_a_refused_launch_logs_once(self):  # P2
        self.run_case("a_refused_launch_logs_once")

    def test_a_refused_launch_closes_the_launcher(self):  # Task 6a: no such app, short of memory, the worker refused
        self.run_case("a_refused_launch_closes_the_launcher")

    # ---- Task 6a's fix round 1 (I1): the launcher's own memory never refuses a pick ----

    def test_a_memory_refusal_during_the_hold_retries_once(self):  # closed (its icons freed), tried once more, and run
        # The glue tells a refusal for memory by its words (apps_task.c's for_memory): every admission's message begins with them, and
        # so does every refusal of a block while an app is loaded or made.
        task = (APPS / "apps_task.c").read_text()
        short = re.search(r'^#define SHORT_OF_MEMORY "([^"]+)"$', task, re.M).group(1)
        oom = re.search(r'^#define OUT_OF_MEMORY "([^"]+)"$', task, re.M).group(1)
        messages = re.findall(r'^#define (APPS_MSG_SHORT_\w+) \\\n\s*"([^"]+)"', (APPS / "apps_pkg.h").read_text(), re.M)
        self.assertEqual({m[0] for m in messages}, {"APPS_MSG_SHORT_OF_MEMORY", "APPS_MSG_SHORT_ONCE_ENDED", "APPS_MSG_SHORT_BESIDE"})
        for name, text in messages:
            with self.subTest(name):
                self.assertTrue(text.startswith(short), text)
        self.assertIn('#define OUT_OF_MEMORY "out of memory: no room to load the app"', (APPS / "apps_store.c").read_text())
        made = re.findall(r'"(out of memory: can\'t make[^"]*)"', (APPS / "apps_rt.c").read_text())
        self.assertEqual(len(made), 3, made)  # the app's heap, its record, its screen
        for text in made:
            self.assertTrue(text.startswith(oom), text)
        self.run_case("a_memory_refusal_during_the_hold_retries_once")

    def test_a_second_memory_refusal_is_reported(self):  # short without the icons too: said twice, tried twice, no more
        self.run_case("a_second_memory_refusal_is_reported")

    def test_other_refusals_do_not_retry(self):  # no such app, no worker, no app (doesn't compile): one try each
        self.run_case("other_refusals_do_not_retry")

    def test_the_dark_closes_an_open_launcher(self):  # final review I1: its icons freed, so an alarm while it sleeps is admitted
        self.run_case("the_dark_closes_an_open_launcher")

    # ---- Task 13's fix round 1 ----

    def test_the_launcher_lists_the_store(self):  # F1: most recent first, every app, the running app named
        self.run_case("the_launcher_lists_the_store")

    def test_every_app_is_an_item(self):  # launcher carousel Task 4: 12 apps, 12 items, with icons; the running app; a poll a frame
        self.run_case("the_launcher_gets_every_app")

    def test_the_launcher_keeps_apps_that_ended(self):  # T4: installed, crashed, no app, hung and back
        self.run_case("the_launcher_keeps_apps_that_ended")

    def test_two_launches_of_one_id_run_it_once(self):  # F10: the second fronts it
        self.run_case("two_launches_of_one_id_run_it_once")

    # ---- Task 17: an alarm for an app that doesn't run ----

    def test_an_alarm_starts_a_stopped_app_and_calls_it_after_start(self):  # X11: the worker loads it; start() may arm the name again
        self.run_case("an_alarm_starts_a_stopped_app_and_calls_it_after_start")

    def test_an_alarm_replaces_the_app_that_runs_with_its_own(self):
        self.run_case("an_alarm_replaces_the_app_that_runs_with_its_own")

    def test_an_alarm_for_a_missing_app_is_dropped_and_its_ring_ends(self):  # "alarm <name> for missing app <id>"
        self.run_case("an_alarm_for_a_missing_app_is_dropped_and_its_ring_ends")

    def test_an_alarm_for_a_quarantined_app_launches_nothing(self):  # W: the refusal is logged, the firing dropped
        self.run_case("an_alarm_for_a_quarantined_app_launches_nothing")

    def test_an_alarm_launch_behind_a_long_job_of_the_worker_is_waited_for(self):  # D: no give-up of a launch the worker has
        self.run_case("an_alarm_launch_behind_a_long_job_is_waited_for")

    def test_a_launch_the_worker_never_reports_is_given_up_at_the_backstop_and_then_runs_nothing(self):  # D
        self.run_case("an_unreported_alarm_launch_is_given_up_and_runs_nothing")

    def test_an_alarm_cancelled_while_its_launch_waits_launches_nothing(self):  # D: the revoked launch
        self.run_case("an_alarm_cancelled_while_its_launch_waits_launches_nothing")

    def test_a_refused_alarm_launch_is_asked_for_again_a_second_later(self):  # not at every round
        self.run_case("a_refused_alarm_launch_is_asked_for_again")

    def test_a_refused_alarm_launch_is_given_up_after_ten_seconds(self):  # D: every wait bounded
        self.run_case("a_refused_alarm_launch_is_given_up_after_ten_seconds")

    def test_a_failed_alarm_launch_drops_only_the_firings_it_was_for(self):  # D
        self.run_case("a_failed_alarm_launch_drops_only_the_firings_it_was_for")

    def test_a_failed_alarm_launch_drops_every_firing_it_was_asked_for(self):  # D: the identity is the last of them
        self.run_case("a_failed_alarm_launch_drops_every_firing_it_was_asked_for")

    def test_a_result_for_another_launch_is_ignored(self):  # D: the identity is what ties a result to its launch
        self.run_case("a_result_for_another_launch_is_ignored")

    def test_an_app_that_crashes_in_start_when_its_alarm_launches_it_loses_its_alarms(self):  # P1
        self.run_case("a_crash_in_start_of_an_alarm_launch_cancels_the_alarms")

    def test_an_app_that_crashes_in_the_alarm_it_was_launched_for_loses_its_alarms(self):  # P1
        self.run_case("a_crash_in_the_launching_alarm_cancels_the_alarms")

    def test_a_crash_after_the_launch_costs_the_app_nothing(self):  # P1's window is the first round after the launch
        self.run_case("a_crash_after_the_launch_costs_the_app_nothing")

    def test_alarms_of_two_stopped_apps_are_told_one_after_the_other(self):
        self.run_case("alarms_of_two_stopped_apps_are_told_one_after_the_other")

    def test_a_launch_whose_alarm_went_does_not_hold_back_the_next_apps(self):  # D: one at a time, and none is remembered for nothing
        self.run_case("a_launch_whose_alarm_went_does_not_hold_back_the_next_apps")

    def test_a_crash_in_alarm_makes_the_loop_look_again_for_the_next_app(self):  # the pass is cut short by an app's end
        self.run_case("a_crash_in_alarm_makes_the_loop_look_again_for_the_next_app")

    def test_a_launch_given_up_lets_the_next_apps_be_asked_for_in_the_same_round(self):  # the pass is cut short by a give-up
        self.run_case("a_launch_given_up_lets_the_next_apps_be_asked_for_in_the_same_round")

    def test_a_launch_given_up_at_the_backstop_lets_the_next_apps_be_asked_for_in_the_same_round(self):  # and so is the backstop's
        self.run_case("a_launch_given_up_at_the_backstop_lets_the_next_apps_be_asked_for_in_the_same_round")

    # ---- Task 18: the store and a launch that is a job of the worker ----

    def test_a_launch_of_a_store_app_does_not_wait_for_its_own_load(self):  # the launch job assists: the load is an op of the same worker
        self.run_case("a_launch_of_a_store_app_does_not_wait_for_its_own_load")

    def test_an_alarm_launch_of_an_app_that_exits_in_start_is_given_up(self):  # no relaunch for ever, as for a crash in start()
        self.run_case("an_alarm_launch_of_an_app_that_exits_in_start_is_given_up")

    def test_a_launch_beside_a_big_app_counts_what_its_end_frees(self):  # N3: admitted against big's heap and package; huge refused up front
        self.run_case("a_launch_beside_a_big_app_counts_what_its_end_frees")

    def test_a_pick_stops_the_loaded_app_whose_room_it_needs(self):  # under the floor beside big: big stopped first, the pick runs
        self.run_case("a_pick_stops_the_loaded_app_whose_room_it_needs")


class RuntimeImagesAtTheEndTest(unittest.TestCase):
    """Connected apps Task 2: an app's runtime images (apps_rt.h) are drawn in place, as its package is, so they go with the package,
    after the layer's reset. AppTaskTest's vm cases (Task 3) hand the app task one through vm.read and follow it to its free, after
    the reset and parked; test_muse_apps_lv.py runs the runtime, its table and the pass through end_app's order; this pins end_app."""

    def test_the_images_go_with_the_package_after_the_reset(self):
        from test_muse_apps_wiring import c_function, strip_c_comments
        task = strip_c_comments((APPS / "apps_task.c").read_text())
        end = c_function(task, "static void end_app(end_t how)")
        take = end.index("apps_rt_images_take(T.rt, images)")
        self.assertRegex(end, r"int n_images = T\.was_published \? apps_rt_images_take\(T\.rt, images\) : 0;",
                         "taken only from an app whose table was published: an unpublished one's never had objects")
        self.assertLess(take, end.index("apps_rt_free(T.rt);"), "taken before the runtime is freed")
        self.assertLess(end.index("unpublish();"), take)
        self.assertLess(end.index("(void)wait_reset(reset);"), end.index("release_pkg(T.pkg, images, n_images, reset);"))
        release = c_function(task, "static void release_pkg(")
        self.assertRegex(release, r"if \(reset_ran\(reset\)\) \{\s*free_pkg\(pkg\);\s*free_images\(images, n_images\);")
        self.assertIn("memcpy(p->images, images, (size_t)n_images * sizeof images[0]);", release)
        parked = c_function(task, "static void free_parked(void)")
        self.assertRegex(parked, r"if \(reset_ran\(p->reset\)\) \{[^}]*free_pkg\(p->pkg\);\s*free_images\(p->images, p->n_images\);")
        self.assertRegex(task, r"void \*images\[APPS_RT_IMAGES_MAX\];\s*/?\*?[^\n]*\n?\s*int n_images;", "parked_t holds them")
        # A freed image the screen has let go of gives its bytes back every round, outside any call.
        self.assertIn("apps_rt_image_collect(T.rt);", c_function(task, "static void run_timers(void)"))


if __name__ == "__main__":
    unittest.main()
