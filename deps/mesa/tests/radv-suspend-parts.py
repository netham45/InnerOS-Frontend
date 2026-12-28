#!/usr/bin/env python3
"""Patch 0087 host test: AGC suspend points of the RADV PS5 winsys.

Compiles and runs radv-suspend-parts.c (the part planner, the call cadence against a fake AGC, the backlog rule, all from
radv_ps5_suspend.h), then checks on the winsys sources that the console path is wired to them: the only call of
sceAgcSuspendPoint is radv_ps5_suspend_point, which holds the lock that serializes suspend points; the kick thread makes its suspend
point through it; a part that is not the last asks for no kick; the submission runs its AGC calls through radv_ps5_issue_parts; the
in-flight word count is kept by claim and retire. Run the full ordered Mesa prepare first, then from the frontend root:
    python3 deps/mesa/tests/radv-suspend-parts.py [--src build/mesa/sources/mesa-26.2.0]
"""
import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
WINSYS = 'src/amd/vulkan/winsys/ps5'
failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print('FAIL', what)


def function_body(text, name):
    """The text of the C function that starts at a line `name(` (return type on the line above)."""
    m = re.search(r'^%s\(' % re.escape(name), text, re.M)
    if not m:
        return None
    start = text.index('{', m.end())
    depth = 0
    for i in range(start, len(text)):
        depth += text[i] == '{'
        depth -= text[i] == '}'
        if depth == 0:
            return text[m.start():i + 1]
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default='build/mesa/sources/mesa-26.2.0')
    ap.add_argument('--cc', default='cc')
    args = ap.parse_args()
    winsys = Path(args.src) / WINSYS

    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'radv-suspend-parts'
        built = subprocess.run([args.cc, '-O1', '-Wall', '-Wextra', '-Werror', '-I', str(winsys),
                                str(HERE / 'radv-suspend-parts.c'), '-o', str(exe)], text=True, capture_output=True)
        check(built.returncode == 0, 'compile radv-suspend-parts.c:\n' + built.stderr)
        if built.returncode == 0:
            ran = subprocess.run([str(exe)], text=True, capture_output=True)
            sys.stdout.write(ran.stdout)
            sys.stderr.write(ran.stderr)
            check(ran.returncode == 0, 'radv-suspend-parts.c')

    cs = (winsys / 'radv_ps5_cs.c').read_text()
    platform = (winsys / 'radv_ps5_platform.c').read_text()
    header = (winsys / 'radv_ps5_suspend.h').read_text()

    # patches 0113 and 0115: the ring and its records (retire, claim, place) and the software queue with its feeder thread, run for real.
    # Both pieces are cut out of radv_ps5_cs.c and compiled into radv-ps5-feeder.c with the AGC, the GPU and the queue services faked.
    ring_begin = cs.find('/* Forgets the ring records the GPU has finished with.')
    ring_end = cs.find("/* A run of a submission's words that must go to the GPU in one AGC submission:")
    feeder_begin = cs.find('/* What the AGC calls of one submission need (radv_ps5_issue_parts). */')
    feeder_end = cs.find('static VkResult\nradv_ps5_cs_submit(')
    check(0 <= ring_begin < ring_end < feeder_begin < feeder_end,
          'radv_ps5_cs.c: the ring code and the issue calls with the feeder lie before radv_ps5_cs_submit')
    if 0 <= ring_begin < ring_end < feeder_begin < feeder_end:
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / 'radv-ps5-ring.inc').write_text(cs[ring_begin:ring_end])
            (Path(tmp) / 'radv-ps5-feeder.inc').write_text(cs[feeder_begin:feeder_end])
            exe = Path(tmp) / 'radv-ps5-feeder'
            built = subprocess.run([args.cc, '-O1', '-Wall', '-Werror', '-pthread', '-I', str(winsys), '-I', tmp,
                                    str(HERE / 'radv-ps5-feeder.c'), '-o', str(exe)], text=True, capture_output=True)
            check(built.returncode == 0, 'compile radv-ps5-feeder.c:\n' + built.stderr)
            if built.returncode == 0:
                ran = subprocess.run([str(exe)], text=True, capture_output=True, timeout=300)
                sys.stdout.write(ran.stdout)
                sys.stderr.write(ran.stderr)
                check(ran.returncode == 0, 'radv-ps5-feeder.c')

    # one sceAgcSuspendPoint call, in radv_ps5_suspend_point, under the lock
    check(len(re.findall(r'\bsceAgcSuspendPoint\s*\(\s*\)', platform)) == 1, 'sceAgcSuspendPoint is called once in platform.c')
    sp = function_body(platform, 'radv_ps5_suspend_point')
    check(sp is not None and 'sceAgcSuspendPoint()' in sp and 'simple_mtx_lock(&radv_ps5_sp_lock)' in sp
          and 'simple_mtx_unlock(&radv_ps5_sp_lock)' in sp and sp.index('simple_mtx_lock') < sp.index('sceAgcSuspendPoint()')
          < sp.index('simple_mtx_unlock'), 'radv_ps5_suspend_point calls sceAgcSuspendPoint under radv_ps5_sp_lock')
    check(not re.search(r'\bsceAgcSuspendPoint\s*\(', cs), 'cs.c makes no suspend point of its own')
    kick = function_body(platform, 'radv_ps5_kick_body')
    check(kick is not None and 'radv_ps5_suspend_point()' in kick and not re.search(r'\bsceAgcSuspendPoint\s*\(', kick),
          'the kick thread makes its suspend point through radv_ps5_suspend_point')

    # a part that is not the last asks for no kick, the last does
    # (the function has a variant per build, so it is cut out by position, not by braces)
    first = platform.index('radv_ps5_submit_words(')
    words = platform[first:platform.index('\nradv_ps5_submit(', first)]
    check(re.search(r'if \(!kick\) \{.*?return 0;\s*\}\s*call_once\(&radv_ps5_kick_once', words, re.S),
          'radv_ps5_submit_words returns before the kick when it is not asked for')
    check(re.search(r'radv_ps5_submit\(.*?\)\s*\{.*?radv_ps5_submit_words\([^;]*true\)', platform, re.S),
          'radv_ps5_submit kicks')
    part = function_body(platform, 'radv_ps5_submit_part')
    check(part is not None and 'false)' in part and 'true)' not in part, 'radv_ps5_submit_part does not kick')
    issue = function_body(cs, 'radv_ps5_issue_submit')
    check(issue is not None and 'last' in issue and 'radv_ps5_submit_part(' in issue
          and re.search(r'radv_ps5_pf_submit_part\([^;]*, last\)', issue), 'only the last part is submitted with a kick')
    check(issue is not None and 'parts_issued' in issue, 'the stall record learns how many parts AGC took')

    # the submission goes through the planner and the issuing loop
    check('radv_ps5_part_plan_add(' in cs and 'radv_ps5_part_plan_init(' in cs, 'cs.c plans parts with radv_ps5_part_plan_*')
    check(len(re.findall(r'radv_ps5_issue_parts\(', cs)) == 1 and 'radv_ps5_submit(words + start' not in cs,
          'the AGC calls of a submission are made by radv_ps5_issue_parts only')
    check(re.search(r'#define RADV_PS5_SPLIT_DUE_DW\s+RADV_PS5_SUSPEND_PART_DW', cs), 'streams ask for a split every RADV_PS5_SUSPEND_PART_DW words')
    sp_between = function_body(cs, 'radv_ps5_issue_suspend_point')
    check(sp_between is not None and 'radv_ps5_suspend_point()' in sp_between, 'the suspend point between parts is radv_ps5_suspend_point')

    # the in-flight words: claimed in both places a record is made, given back by retire, waited on in claim
    check(cs.count('queue->in_flight_words += count;') == 2, 'claim adds the words in both claim paths')
    retire = function_body(cs, 'radv_ps5_queue_retire')
    check(retire is not None and 'queue->in_flight_words -= oldest->words;' in retire, 'retire gives the words back')
    claim = function_body(cs, 'radv_ps5_queue_claim')
    check(claim is not None and claim.count('.words = count') == 2, 'claim records the words')

    # patch 0113: vkQueueSubmit never waits for the GPU on the count or the words in flight; it puts the submission into the software
    # queue (radv_ps5_feeder_publish) and a feeder thread hands at most RADV_PS5_HW_SUBMISSION_LIMIT (amdgpu_sched_hw_submission's
    # default, 2) submissions to AGC at a time, waiting for the oldest (after asking for its suspend point) otherwise
    check(claim is not None and 'radv_ps5_backlog_must_wait' not in claim and 'radv_ps5_feed_decide' not in claim
          and 'radv_ps5_hw_queue_full' not in claim, 'claim does not wait for the hardware queue')
    submit = function_body(cs, 'radv_ps5_cs_submit')
    check(submit is not None and 'radv_ps5_issue_parts(' not in submit and 'radv_ps5_queue_agc' not in submit, 'radv_ps5_cs_submit makes no AGC call')
    check(submit is not None and re.search(r'radv_ps5_feeder_publish\(queue, job\);\s*simple_mtx_unlock\(&queue->submit_lock\);', submit),
          'the submission is published to the feeder under submit_lock')

    # patch 0115: nothing in vkQueueSubmit waits for the GPU. The words are placed without waiting (a ring range or host memory the feeder
    # copies from), the tessellation factor ring change rides on the submission and is made by the feeder, the clock read takes no place
    # in a queue order, and the ticket machinery is gone.
    check(submit is not None and 'radv_ps5_queue_place(queue, count, seq, &staged)' in submit and 'radv_ps5_queue_wait' not in submit
          and 'radv_ps5_queue_claim(' not in submit and 'goto retry' not in submit,
          'radv_ps5_cs_submit places its words without waiting and has no wait for the GPU')
    check(submit is not None and 'radv_ps5_set_tess_factor_ring(' not in submit and 'radv_ps5_set_hs_offchip_param(' not in submit
          and 'job->set_tf_ring = change_tf_ring;' in submit and 'job->set_hs_offchip = set_hs_offchip;' in submit,
          'the tessellation factor ring and off-chip parameter calls are carried by the submission, not made by it')
    check(claim is not None and len(re.findall(r'radv_ps5_queue_wait_unlocked\(', claim)) == 2
          and len(re.findall(r'if \(!may_wait\) \{\s*\*would_block = true;\s*return NULL;\s*\}\s*(?:if \(!)?radv_ps5_queue_wait_unlocked\(', claim)) == 2,
          'claim waits for the GPU only when it may, and says it would block otherwise')
    place = function_body(cs, 'radv_ps5_queue_place')
    check(place is not None and 'radv_ps5_queue_claim(queue, count, seq, false, &retry, &would_block)' in place and 'staged_pending' in place
          and 'malloc(' in place, 'radv_ps5_queue_place claims without waiting and falls back to host memory, in sequence order')
    feeder = function_body(cs, 'radv_ps5_feeder_body')
    check(feeder is not None and 'radv_ps5_queue_claim(queue, count, job->issue.seq, true, &retry, &would_block)' in feeder
          and 'radv_ps5_feed_newest(' in feeder and 'radv_ps5_set_tess_factor_ring(' in feeder and 'radv_ps5_set_hs_offchip_param(' in feeder
          and feeder.index('radv_ps5_feed_newest(') < feeder.index('radv_ps5_set_tess_factor_ring(') < feeder.index('radv_ps5_issue_parts('),
          'the feeder gives staged words their ring range and sets the tessellation ring after the GPU has idled, before the parts')
    clock = function_body(cs, 'radv_ps5_read_gpu_clock')
    check(clock is not None and 'submit_lock' not in clock and 'agc_ticket' not in clock and 'simple_mtx_lock(&radv_ps5_agc_lock)' in clock,
          'the clock read takes no place in the submission order and no submit_lock')
    winsys_c = (winsys / 'radv_ps5_winsys.c').read_text()
    winsys_h = (winsys / 'radv_ps5_winsys.h').read_text()
    check('agc_ticket' not in winsys_c + winsys_h + cs and 'agc_quiesce' not in winsys_c + winsys_h + cs and 'agc_serving' not in winsys_c + winsys_h,
          'the AGC ticket machinery is gone')
    check('simple_mtx_lock(&radv_ps5_agc_lock);' in (function_body(cs, 'radv_ps5_issue_submit') or '')
          and 'radv_ps5_agc_lock' in (function_body(cs, 'radv_ps5_feeder_body') or ''),
          'the feeder\'s AGC calls and the clock read exclude one another by radv_ps5_agc_lock')
    feeder = function_body(cs, 'radv_ps5_feeder_body')
    check(feeder is not None and 'radv_ps5_feed_decide(' in feeder and 'radv_ps5_issue_parts(' in feeder
          and feeder.index('radv_ps5_kick_urgent_hint();') < feeder.index('radv_ps5_queue_wait_seq(queue, wait_seq, OS_TIMEOUT_INFINITE)')
          and 'radv_ps5_feed_issued(' in feeder and 'radv_ps5_feed_dropped(' in feeder and 'radv_ps5_queue_mark_lost(queue)' in feeder,
          'the feeder decides by radv_ps5_feed_decide, asks for the suspend point before it waits, and marks the queue lost when AGC refuses')
    check(re.search(r'#define RADV_PS5_HW_SUBMISSION_LIMIT 2u', header) and 'radv_ps5_feed_decide(' in header,
          'the limit is 2, amdgpu_sched_hw_submission\'s default')

    # patch 0116: a sparse bind holds the queue (the GPU runs only what was published before, the feeder hands over nothing later) instead
    # of waiting once for a snapshot of the published submissions
    bo = (winsys / 'radv_ps5_bo.c').read_text()
    begin = function_body(bo, 'radv_ps5_sparse_bind_begin') or ''
    end_ = function_body(bo, 'radv_ps5_sparse_bind_end') or ''
    bind = function_body(bo, 'radv_ps5_buffer_virtual_bind') or ''
    check('radv_ps5_queue_hold(queue)' in begin and 'radv_ps5_queue_release(queue)' in end_ and 'radv_ps5_queue_wait' not in begin + end_ + bind,
          'the bind scope holds and releases the queue and waits for no snapshot')
    check(re.search(r'if \(!scoped\) \{[^}]*radv_ps5_queue_hold\(queue\)', bind) and bind.count('radv_ps5_queue_release(queue)') == 2
          and 'bind_scope.waited' not in bo, 'a bind outside a scope holds the queue itself, and releases it on every path')
    hold = function_body(cs, 'radv_ps5_queue_hold') or ''
    check('queue->submitted_seq' in hold and 'simple_mtx_lock(&queue->submit_lock)' in hold and 'holds++' in hold
          and 'radv_ps5_queue_wait_seq(queue, target, OS_TIMEOUT_INFINITE)' in hold and 'radv_ps5_queue_release(queue)' in hold,
          'the hold registers under submit_lock, then waits for everything published or committed before it')
    feeder = function_body(cs, 'radv_ps5_feeder_body') or ''
    check(re.search(r'while \(radv_ps5_feeder\.holds && job->issue\.seq > radv_ps5_feeder\.hold_seq\)\s*cnd_wait', feeder)
          and 'radv_ps5_feeder.handing = job->issue.seq;' in feeder and feeder.index('radv_ps5_feeder.holds') < feeder.index('radv_ps5_feed_decide('),
          'the feeder hands over nothing published after a hold until it is released')

    check('RADV_PS5_SUSPEND_PART_DW' in header and 'RADV_PS5_BACKLOG_MAX_DW' in header, 'the constants are in radv_ps5_suspend.h')

    # patch 0089: every part starts with the drain and the preamble, every part but the last ends drained and written back, and
    # a split is deferred while something lives in the hardware that a drain cannot give back
    check(cs.count('radv_ps5_part_head_words(at)') == 2 and cs.count('radv_ps5_acquire_words(') == 2,
          'both part starts use radv_ps5_part_head_words (the only other acquire is inside it)')
    check(re.search(r'if \(unit->starts_part\) \{[^}]*?radv_ps5_part_tail_words\(at\);.*?radv_ps5_part_head_words\(at\);', cs, re.S),
          'a part that is followed by another ends with radv_ps5_part_tail_words')
    check('RADV_PS5_PART_TAIL_DW' in header and 'plan->count += RADV_PS5_PART_TAIL_DW + plan->preamble;' in header,
          'the planner counts the tail of every part but the last')
    cmdbuf = (Path(args.src) / 'src/amd/vulkan/radv_cmd_buffer.c').read_text()
    split = function_body(cmdbuf, 'radv_split_cmd_stream_if_due')
    check(split is not None and 'cmd_buffer->gang.cs' in split and 'state->dma_is_busy' in split,
          'radv_split_cmd_stream_if_due defers while a gang stream or CP DMA is live')

    # patch 0091: the kick thread makes its suspend point by radv_ps5_kick_delay_ns, at once for a sync-fd export or a drained queue
    kick = function_body(platform, 'radv_ps5_kick_body')
    check(kick is not None and 'radv_ps5_kick_delay_ns(' in kick and 'radv_ps5_kick_queue_idle(&run)' in kick
          and 'cnd_timedwait(' in kick and 'radv_ps5_suspend_point()' in kick, 'the kick thread waits by the cadence rule, then makes the suspend point')
    check(re.search(r'radv_ps5_kick_urgent = false;\s*radv_ps5_kick_pending = false;', kick or ''),
          'a suspend point of the kick thread consumes the urgent hint with the pending request')
    spoint = function_body(platform, 'radv_ps5_suspend_point')
    check(spoint is not None and 'radv_ps5_sp_last_ns' in spoint, 'both callers of radv_ps5_suspend_point count for the interval')
    check('radv_ps5_kick_urgent_hint();' in cs and 'radv_ps5_sync_signals_export(signal_count, signals)' in cs,
          'a submission that signals an exported sync-fd asks for the suspend point at once')
    sync = function_body((winsys / 'radv_ps5_sync.c').read_text(), 'radv_ps5_sync_signals_export')
    check(sync is not None and '->exports != NULL' in sync, 'the export probe looks at the sync-fd exports waiting for the signal')
    check('RADV_PS5_KICK_INTERVAL_NS UINT64_C(6000000)' in header, 'the interval is one constant, 6 ms')
    # the suspend points between parts stay (they bound the work behind the marker)
    check(re.search(r'if \(i \+ 1 < parts\)\s*ops->suspend_point\(user, i\);', header), 'the suspend points between parts are kept')

    if failures:
        print('%d failure(s)' % failures)
        return 1
    print('radv-suspend-parts.py: ok')
    return 0


if __name__ == '__main__':
    sys.exit(main())
