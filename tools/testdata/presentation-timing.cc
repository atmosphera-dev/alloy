// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/stream/presentation_timing.h"
#include <cassert>
#include <iostream>
int main() {
  using namespace alloy::guest::stream;
  PresentationTimingModel untouched(60, 16);
  for (uint64_t begin=1000000; begin<2000000; begin+=16667) untouched.BeginFrame(begin,16667,false);
  assert(!untouched.phase()); assert(untouched.receipt_count()==16);
  std::cout << "NoFeedbackLeavesNativeCadenceUntouched PASS\n";
  PresentationTimingModel model(60,16);
  model.BeginFrame(1000000,16667,false);
  PresentationTiming sample{1,1016667,1005000,1008000,1008100,1010000,1023000,16666667,1000};
  assert(model.Update(sample,1030000)); assert(model.phase());
  assert(model.phase()->budget_us==5100);
  assert(model.phase()->timebase==1003900);
  assert(model.phase()->interval_us==16667);
  PresentationTimingModel exact_sixty(60, 16);
  exact_sixty.BeginFrame(1000000,16666,false);
  auto exact=sample;exact.reference=1016666;exact.refresh_ns=16666666;
  assert(exact_sixty.Update(exact,1030000));assert(exact_sixty.phase());
  assert(exact_sixty.phase()->interval_us==16667);
  assert(!model.Update(sample,1030000));
  auto invalid=sample;invalid.epoch=2;invalid.presented=UINT64_MAX;
  assert(!model.Update(invalid,1030000));assert(model.phase()->epoch==1);
  PresentationTiming clear{};clear.epoch=2;assert(model.Update(clear,1030000));assert(!model.phase());
  assert(!model.Update(sample,1030000));
  sample.epoch=2;assert(!model.Update(sample,1030000));
  sample.epoch=3;model.BeginFrame(1000000,16667,false);
  assert(model.Update(sample,1030000));assert(model.phase()->epoch==3);
  model.Reset();assert(!model.phase());assert(model.receipt_count()==0);
  PresentationTimingModel coalesced(60,2);
  coalesced.BeginFrame(1000000,16667,true);assert(coalesced.Update(sample,1030000));assert(!coalesced.phase());
  PresentationTimingModel thirty(30,2);
  thirty.BeginFrame(1000000,16667,false);assert(thirty.Update(sample,1030000));assert(thirty.phase());
  assert(thirty.phase()->interval_us==33334);
  assert(thirty.phase()->timebase==1010000-(33334-13000)-1000);
  PresentationTimingModel recovery(60,2);
  recovery.BeginFrame(1000000,16667,false);
  auto delayed=sample;delayed.epoch=1;delayed.ready=1016500;
  delayed.selected=1016500;delayed.submitted=1016600;delayed.uncertainty=1000;
  assert(recovery.Update(delayed,1030000));assert(!recovery.phase());
  for (uint64_t step=1;step<=2;++step) {
    const uint64_t begin=1000000+step*16667;
    recovery.BeginFrame(begin,16667,false);
    PresentationTiming timely{1,begin+16667,begin+5000,begin+8000,begin+8100,
        begin+10000,begin+23000,16666667,1000};
    assert(recovery.Update(timely,begin+30000));
  }
  assert(recovery.phase());assert(recovery.phase()->budget_us==5100);
  TimingMailbox<uint64_t> mailbox;
  assert(mailbox.Put(1)==1);
  for (uint64_t i=2;i<=100000;++i) assert(!mailbox.Put(i));
  assert(mailbox.Complete()==100000);assert(!mailbox.Complete());assert(mailbox.Put(100001)==100001);
  mailbox.Reset();assert(!mailbox.Complete());
  std::cout << "PRESENTATION_TIMING_MODEL_AND_MAILBOX_PASS\n";
}
