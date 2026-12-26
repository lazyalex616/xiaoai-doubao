#ifdef NDEBUG
#undef NDEBUG
#endif
#include "audio/prompt_mix.hpp"

#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <new>
#include <sys/mman.h>
#include <sys/prctl.h>

namespace pm = xiaoai_plus::audio::prompt_mix;

namespace {
// All mixer operations are fake. Shared memory lets the test observe the real
// watchdog even if its owner exits without invoking any destructors.
struct State {
  pm::Stereo volume{101, 205};
  bool missing = false;
  bool changed = false;
  bool fail_subscribe = false;
  bool fail_read = false;
  bool no_readback = false;
  bool mismatch_left = false;
  bool mismatch_right = false;
  bool exit_before_receipt = false;
  bool bad_exit = false;
  int busy = 0;
  int fail_write = 0;
  int unrelated_fd = -1;
  int writes = 0;
};
State* state;

struct Fake {
  bool locked = false;
  bool Open() {
    if (state->unrelated_fd >= 0) {
      assert(fcntl(state->unrelated_fd, F_GETFD) == -1 && errno == EBADF);
    }
    return !state->missing;
  }
  int Fd() const { return -1; }
  bool Close() {
    assert(!locked);
    return !state->bad_exit;
  }
  bool Lock() {
    assert(!locked);
    if (state->busy > 0) {
      --state->busy;
      return false;
    }
    locked = true;
    return true;
  }
  bool Unlock() {
    assert(locked);
    locked = false;
    return true;
  }
  bool Read(pm::Stereo& volume) {
    volume = state->volume;
    if (state->writes == 2) {
      if (state->exit_before_receipt) _exit(0);
      if (state->no_readback) return false;
      if (state->mismatch_left) ++volume.left;
      if (state->mismatch_right) ++volume.right;
    }
    return !state->fail_read;
  }
  bool Write(pm::Stereo volume) {
    assert(locked);
    if (state->fail_write > 0) {
      --state->fail_write;
      return false;
    }
    ++state->writes;
    state->volume = volume;
    return true;
  }
  bool Subscribe() {
    if (state->fail_subscribe) state->fail_write = 1;
    return !state->fail_subscribe;
  }
  bool Changed() {
    // Simulate INFO notifications from the driver's LOCK/UNLOCK, including
    // a possible VALUE change coalesced into that same event.
    snd_ctl_event event{};
    event.type = SNDRV_CTL_EVENT_ELEM;
    event.data.elem.id.numid = 7;
    event.data.elem.mask = SNDRV_CTL_EVENT_MASK_INFO;
    if (state->changed) event.data.elem.mask |= SNDRV_CTL_EVENT_MASK_VALUE;
    return pm::Softvol::Revokes(event, 7);
  }
};
using Owner = pm::Owner<Fake>;

void Original() {
  assert(state->volume.left == 101 && state->volume.right == 205);
  assert(state->writes == 2);
}

void TestLease() {
  snd_ctl_event event{};
  event.type = SNDRV_CTL_EVENT_ELEM;
  event.data.elem.id.numid = 7;
  event.data.elem.mask = SNDRV_CTL_EVENT_MASK_VALUE;
  assert(pm::Softvol::Revokes(event, 7));
  assert(!pm::Softvol::Revokes(event, 8));
  event.data.elem.mask = SNDRV_CTL_EVENT_MASK_REMOVE;
  assert(pm::Softvol::Revokes(event, 7));
  Fake mixer;
  pm::Lease<Fake> lease(mixer);
  state->busy = 1;
  assert(!lease.Mute());
  state->fail_read = true;
  assert(!lease.Mute());
  state->fail_read = false;
  state->fail_write = 1;
  assert(!lease.Mute());
  assert(state->writes == 0 && !mixer.locked);
  state->fail_subscribe = true;
  assert(!lease.Mute());
  Original();

  *state = {};
  state->volume = {};
  assert(!lease.Mute());
  assert(!lease.Restore());
  assert(!mixer.locked && state->writes == 0);

  *state = {};
  assert(lease.Mute());
  assert(!mixer.locked && state->volume.Silent());
  state->busy = 1;
  state->fail_write = 1;
  assert(!lease.Restore());  // Recovery succeeded, but encountered errors.
  assert(!lease.Restore());
  Original();

  *state = {};
  assert(lease.Mute());
  state->volume = {0, 33};  // Changed one channel without an event.
  assert(!lease.Restore());
  assert(state->writes == 1 && state->volume.right == 33);

  *state = {};
  assert(lease.Mute());
  state->changed = true;  // External volume change, then muted again.
  assert(!lease.Restore());
  assert(state->writes == 1 && state->volume.Silent());
  assert(!mixer.locked);
}

void TestOwner() {
  Owner owner;
  *state = {};
  state->missing = true;
  assert(!owner.Available() && !owner.Begin(500));
  *state = {};
  assert(owner.Available());
  assert(!owner.Begin(0) && !owner.Begin(10001));
  assert(owner.Begin(3000) && owner.Active());
  assert(!owner.Begin(500));
  assert(state->volume.Silent());
  assert(owner.End());
  assert(!owner.End());
  assert(!owner.Active());
  Original();

  for (auto fault : {&State::no_readback, &State::mismatch_left, &State::mismatch_right,
                     &State::exit_before_receipt, &State::bad_exit}) {
    *state = {};
    state->*fault = true;
    assert(owner.Begin(3000));
    assert(!owner.End());
    Original();  // A write alone does not prove success.
  }

  *state = {};
  assert(owner.Begin(3000));
  state->changed = true;
  assert(!owner.End());
  assert(state->volume.Silent() && state->writes == 1);

  *state = {};
  assert(owner.Begin(3000));
  state->volume = {9, 22};
  assert(!owner.End());
  assert(state->volume.left == 9 && state->volume.right == 22 && state->writes == 1);

  *state = {};
  assert(owner.Begin(80));
  const auto limit = pm::Millis() + 2000;
  while (owner.Active() && pm::Millis() < limit) poll(nullptr, 0, 2);
  assert(!owner.Active());
  assert(!owner.End());
  Original();
}

void TestLostAcknowledgement() {
  *state = {};
  int stop[2], ready[2];
  assert(pipe(stop) == 0 && pipe(ready) == 0);
  state->unrelated_fd = stop[1];
  close(ready[0]);  // Child must survive EPIPE and restore before exiting.
  const auto parent = getpid();
  const auto child = fork();
  assert(child >= 0);
  if (!child) {
    Fake fake;
    pm::Watch(fake, stop[0], ready[1], parent, pm::Millis() + 3000);
    _exit(0);
  }
  close(stop[0]);
  close(ready[1]);
  int status = 0;
  assert(waitpid(child, &status, 0) == child);
  close(stop[1]);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  Original();
}

void TestParentExit() {
  *state = {};
  assert(prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) == 0);
  const auto start = pm::Millis();
  const auto child = fork();
  assert(child >= 0);
  if (!child) {
    Owner owner;
    _exit(owner.Begin(5000) ? 0 : 1);  // No End(), no destructor.
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(waitpid(-1, &status, 0) > 0);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(pm::Millis() - start < 3000);
  Original();
}
}  // namespace

int main() {
  void* storage = mmap(nullptr, sizeof(State), PROT_READ | PROT_WRITE,
                       MAP_ANONYMOUS | MAP_SHARED, -1, 0);
  assert(storage != MAP_FAILED);
  state = new (storage) State;
  TestLease();
  TestOwner();
  TestLostAcknowledgement();
  TestParentExit();
  assert(munmap(storage, sizeof(State)) == 0);
  std::puts("prompt_mix offline tests passed");
}
