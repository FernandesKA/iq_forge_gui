#include <cmath>
#include <memory>

#include "app_state.h"
#include "iq_file.h"
#include "test_framework.h"

using namespace iqforge;

namespace {
SampleBuffer rampSamples(size_t count) {
  SampleBuffer data;
  data.reserve(count);
  for (size_t i = 0; i < count; ++i) data.push_back(Sample(static_cast<float>(i), 0.0f));
  return data;
}
} // namespace

void run_signal_viewer_timeline_tests() {
  // The playhead is the newest sample (right edge). A window of 4 ending at
  // sample 8 therefore covers 5..8 -- earlier samples have been dropped.
  {
    AppState state;
    state.svActiveRateHz = 10.0;
    state.svLoop = true;
    state.svWindowSamples = 4;
    state.svSource = std::make_shared<IQFileSource>(rampSamples(10), true);

    state.seekSignalViewer(8);
    CHECK(state.svPlayheadSample == 8);
    CHECK(state.svWindowStart == 5);
    CHECK(state.svTimeDomain.size() == 4);
    for (size_t i = 0; i < 4; ++i) CHECK(state.svTimeDomain[i].real() == 5.0f + static_cast<float>(i));
  }

  // Near the start of the file the window simply isn't full yet (it no
  // longer wraps around EOF, so local plot coordinates always map linearly
  // to recording positions).
  {
    AppState state;
    state.svActiveRateHz = 10.0;
    state.svLoop = true;
    state.svWindowSamples = 4;
    state.svSource = std::make_shared<IQFileSource>(rampSamples(10), true);

    state.seekSignalViewer(1);
    CHECK(state.svPlayheadSample == 1);
    CHECK(state.svWindowStart == 0);
    CHECK(state.svTimeDomain.size() == 2);
    CHECK(state.svTimeDomain[0].real() == 0.0f);
    CHECK(state.svTimeDomain[1].real() == 1.0f);
  }

  // Non-looping: the cursor can travel all the way to the last sample; the
  // window just slides forward and drops older samples (it does not clamp to
  // total - window).
  {
    AppState state;
    state.svActiveRateHz = 10.0;
    state.svLoop = false;
    state.svWindowSamples = 4;
    state.svSource = std::make_shared<IQFileSource>(rampSamples(10), false);

    state.seekSignalViewer(8);
    CHECK(state.svPlayheadSample == 8);
    CHECK(state.svTimeDomain.size() == 4);
    for (size_t i = 0; i < 4; ++i) CHECK(state.svTimeDomain[i].real() == 5.0f + static_cast<float>(i));

    state.seekSignalViewer(9);
    CHECK(state.svPlayheadSample == 9);
    CHECK(state.svTimeDomain.size() == 4);
    for (size_t i = 0; i < 4; ++i) CHECK(state.svTimeDomain[i].real() == 6.0f + static_cast<float>(i));
  }

  // Seeking past the end wraps in looping mode (the slider's max is total-1,
  // but the helper is the last line of defense for odd values).
  {
    AppState state;
    state.svActiveRateHz = 10.0;
    state.svLoop = true;
    state.svWindowSamples = 4;
    state.svSource = std::make_shared<IQFileSource>(rampSamples(10), true);

    state.seekSignalViewer(13);
    CHECK(state.svPlayheadSample == 3);
    CHECK(state.svTimeDomain.size() == 4);
    for (size_t i = 0; i < 4; ++i) CHECK(state.svTimeDomain[i].real() == static_cast<float>(i));
  }

  // Requesting a bigger window than the file has shrinks it to the file size
  // instead of reading out of bounds.
  {
    AppState state;
    state.svActiveRateHz = 10.0;
    state.svLoop = false;
    state.svWindowSamples = 100;
    state.svSource = std::make_shared<IQFileSource>(rampSamples(10), false);

    state.seekSignalViewer(0);
    CHECK(state.svWindowSamples == 10);
    CHECK(state.svTimeDomain.size() == 10);
  }

  // The Signal Viewer window is not capped at the old 8192-sample rolling
  // buffer size -- it is only bounded by the recording itself.
  {
    AppState state;
    state.svActiveRateHz = 1e6;
    state.svLoop = false;
    state.svWindowSamples = 12000;
    state.svSource = std::make_shared<IQFileSource>(rampSamples(20000), false);

    state.seekSignalViewer(15000);
    CHECK(state.svWindowSamples == 12000);
    CHECK(state.svTimeDomain.size() == 12000);
    CHECK(state.svTimeDomain.front().real() == 3001.0f);
    CHECK(state.svTimeDomain.back().real() == 15000.0f);
  }

  // The amplitude overview stores one peak |A| per bucket, so a short burst
  // stays visible even when surrounded by quiet samples.
  {
    AppState state;
    SampleBuffer data = {{3.0f, 4.0f}, {0.0f, 0.0f}, {-6.0f, 8.0f}, {1.0f, 0.0f}};
    state.svSource = std::make_shared<IQFileSource>(std::move(data), false);
    state.rebuildSignalViewerAmplitude();

    CHECK(state.svAmplitudeEnvelope.size() == 4);
    CHECK_NEAR(state.svAmplitudeEnvelope[0], 5.0f, 1e-6);
    CHECK_NEAR(state.svAmplitudeEnvelope[1], 0.0f, 1e-6);
    CHECK_NEAR(state.svAmplitudeEnvelope[2], 10.0f, 1e-6);
    CHECK_NEAR(state.svAmplitudeEnvelope[3], 1.0f, 1e-6);
  }
}
