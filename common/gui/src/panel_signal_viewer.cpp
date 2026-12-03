#include "panel_signal_viewer.h"

#include <imgui.h>
#include <implot.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

#include "async_iq_load.h"
#include "file_browser.h"
#include "freq_input.h"
#include "iq_file.h"
#include "load_progress.h"
#include "measurements.h"
#include "plot_format.h"
#include "plot_zoom_controls.h"

namespace iqforge {

namespace {

// Compact mm:ss.mmm / h:mm:ss.mmm timecode for the timeline readouts -- the
// generic formatSeconds() falls back to nanoseconds below 1 us, which reads
// oddly for a playback position of zero.
std::string formatTimelineTime(double seconds) {
  if (seconds < 0.0) seconds = 0.0;
  const long long totalMs = std::llround(seconds * 1000.0);
  const long long ms = totalMs % 1000;
  const long long totalSeconds = totalMs / 1000;
  const long long s = totalSeconds % 60;
  const long long m = (totalSeconds / 60) % 60;
  const long long h = totalSeconds / 3600;
  char buf[32];
  if (h > 0) {
    std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld.%03lld", h, m, s, ms);
  } else {
    std::snprintf(buf, sizeof buf, "%02lld:%02lld.%03lld", m, s, ms);
  }
  return buf;
}

// Opens [lo, hi] as the displayed window: sets the window length to the
// selected span, pauses playback so it stays put, and seeks the playhead to
// its start. Used by both a mouse-drag on the amplitude overview and the
// "Open selection" button.
void openSignalViewerRange(AppState& state, size_t lo, size_t hi, double rateHz) {
  if (!state.svSource) return;
  const size_t total = state.svSource->totalSamples();
  if (total == 0) return;
  hi = std::min(hi, total - 1);
  lo = std::min(lo, hi);
  const size_t span = hi - lo + 1;
  state.svWindowSamples = span;
  state.svFrozen = true;
  // The playhead is the window's right edge, so seek to hi: the resulting
  // window is exactly [lo, hi].
  state.seekSignalViewer(hi);
  // Force the plots to re-fit their Y axes to the newly shown section.
  ++state.svSignalGeneration;
  state.log("Signal Viewer: opened section at " + formatTimelineTime(static_cast<double>(lo) / rateHz) + " (" +
            std::to_string(span) + " samples)");
}

// Scrubber + whole-recording amplitude overview for the loaded Signal Viewer
// file. Drawn from the Control panel (not the plot window) since these are
// navigation controls; they only ever move svPlayheadSample/svWindowSamples,
// which updateDisplays()/refreshSignalViewerWindow() then turn into the
// window the plots actually show.
void drawSignalViewerTimeline(AppState& state) {
  if (!state.svSource) return;
  const SampleBuffer& data = state.svSource->data();
  const size_t total = data.size();
  if (total == 0) return;

  // Saves are normalized to full scale, but a raw file with no sample rate
  // recovered is still usable -- fall back to samples-as-seconds instead of
  // dividing by zero.
  const double rateHz = state.svActiveRateHz > 0.0 ? state.svActiveRateHz : 1.0;
  const double durationSec = static_cast<double>(total) / rateHz;
  const size_t window = std::clamp(state.svWindowSamples, size_t{1}, total);

  if (ImGui::Button(state.svFrozen ? "Play" : "Pause")) state.svFrozen = !state.svFrozen;
  sameLineOrWrap(wrapButtonWidth("Restart"));
  if (ImGui::Button("Restart")) state.seekSignalViewer(0);
  ImGui::SameLine();
  ImGui::Text("%s / %s", formatTimelineTime(static_cast<double>(state.svPlayheadSample) / rateHz).c_str(),
              formatTimelineTime(durationSec).c_str());

  // The playhead is the newest sample shown, so it can travel through the
  // whole recording -- the window simply drops older samples as it moves.
  const double maxPosSec = static_cast<double>(total > 0 ? total - 1 : 0) / rateHz;
  float posSec = static_cast<float>(static_cast<double>(state.svPlayheadSample) / rateHz);
  ImGui::SetNextItemWidth(-1.0f);
  if (ImGui::SliderFloat("##sv_timeline", &posSec, 0.0f, static_cast<float>(maxPosSec), "%.6f s")) {
    state.seekSignalViewer(static_cast<size_t>(std::llround(static_cast<double>(posSec) * rateHz)));
  }
  // Keep the playhead parked while the thumb is held; otherwise the preview
  // would keep advancing underneath the drag.
  state.svScrubbing = ImGui::IsItemActive();
  if (ImGui::IsItemHovered()) ImGui::SetTooltip("Drag to move through the recording");

  // Actual span currently held in the window -- same rules as
  // AppState::refreshSignalViewerWindow(): whole file when the window covers
  // it, otherwise ending at the playhead (contiguous, no wrap).
  size_t viewCount = 0;
  size_t viewStart = 0;
  if (window >= total) {
    viewCount = total;
    viewStart = 0;
  } else {
    viewCount = std::min(window, state.svPlayheadSample + 1);
    viewStart = state.svPlayheadSample + 1 - viewCount;
  }
  ImGui::TextDisabled("Window: %s (%zu samples), newest sample %s",
                      formatSeconds(static_cast<double>(window) / rateHz).c_str(), window,
                      formatTimelineTime(static_cast<double>(state.svPlayheadSample) / rateHz).c_str());
  ImGui::TextDisabled("Covers samples %zu..%zu", viewStart, viewStart + viewCount - 1);

  // Manual window length in samples -- not capped to the old 8192-sample
  // rolling-buffer limit, only to the recording itself.
  ImGui::SeparatorText("View window");
  auto setWindowSamples = [&](size_t samples) {
    samples = std::clamp<size_t>(samples, size_t{1}, total);
    if (samples == state.svWindowSamples) return;
    state.svWindowSamples = samples;
    // Pause while the window is being re-sized: keeping playback running
    // with e.g. the whole file shown would rebuild and redraw all of it
    // every frame.
    state.svFrozen = true;
    state.seekSignalViewer(state.svPlayheadSample);
    // A manual window change should show the whole new window, not keep a
    // zoom/pan range mapped to the previous one.
    ++state.svSignalGeneration;
  };

  ImU64 windowSamples = static_cast<ImU64>(window);
  ImGui::SetNextItemWidth(150.0f);
  if (ImGui::InputScalar("Window (samples)##sv_window_samples", ImGuiDataType_U64, &windowSamples)) {
    setWindowSamples(static_cast<size_t>(windowSamples));
  }
  sameLineOrWrap(wrapButtonWidth("Full file"));
  if (ImGui::Button("Full file")) {
    state.svWindowSamples = total;
    state.svPlayheadSample = total - 1;
    state.svFrozen = true;
    state.seekSignalViewer(total - 1);
    ++state.svSignalGeneration;
  }
  if (window > 200000) {
    ImGui::TextDisabled("Large window -- redraw may be slow (pause is recommended).");
  }

  ImGui::SeparatorText("Recording amplitude");
  if (state.svAmplitudeEnvelope.empty()) {
    state.rebuildSignalViewerAmplitude();
  }

  if (!state.svAmplitudeEnvelope.empty() && durationSec > 0.0) {
    const int n = static_cast<int>(state.svAmplitudeEnvelope.size());
    // Both axes are reused every frame (the overview always shows the whole
    // file), so keep a scratch X buffer instead of rebuilding it per pixel.
    static std::vector<float> xs;
    xs.resize(static_cast<size_t>(n));
    float yMax = 0.0f;
    for (int i = 0; i < n; ++i) {
      xs[static_cast<size_t>(i)] = static_cast<float>((i + 0.5) / n * durationSec);
      yMax = std::max(yMax, state.svAmplitudeEnvelope[static_cast<size_t>(i)]);
    }
    if (!(yMax > 0.0f)) yMax = 1.0f;

    ImGui::PushID("sv_amplitude_overview");
    // Plain left-drag on this overview both selects and opens a section.
    // ImPlot's own box-select (Shift+drag elsewhere) is disabled here so the
    // two gestures don't overlap; unlike the measurement plots, this one is a
    // navigation control.
    static bool draggingOverview = false;
    static size_t dragStartSample = 0;
    bool openSelectionRequested = false;
    size_t openSelectionLo = 0;
    size_t openSelectionHi = 0;

    if (ImPlot::BeginPlot("##sv_amp_overview", ImVec2(-1.0f, 120.0f), ImPlotFlags_NoBoxSelect)) {
      ImPlot::SetupAxes("Time (s)", "Peak |A|");
      // An overview should stay an overview: pin X to the whole recording so
      // ImPlot's own wheel-zoom can't turn it into a narrow view of one
      // gesture's range.
      ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, durationSec, ImPlotCond_Always);
      ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, static_cast<double>(yMax) * 1.1, ImPlotCond_Always);

      ImPlot::PlotLine("Peak |A|", xs.data(), state.svAmplitudeEnvelope.data(), n);

      auto xToSample = [&](double x) {
        const long long idx = std::llround(x * rateHz);
        return static_cast<size_t>(std::clamp<long long>(idx, 0, static_cast<long long>(total) - 1));
      };

      if (ImPlot::IsPlotHovered()) {
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
          draggingOverview = true;
          dragStartSample = xToSample(ImPlot::GetPlotMousePos().x);
          state.svOverviewSelectionActive = true;
          state.svOverviewSelStart = dragStartSample;
          state.svOverviewSelEnd = dragStartSample;
        } else if (draggingOverview && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
          state.svOverviewSelectionActive = true;
          state.svOverviewSelStart = dragStartSample;
          state.svOverviewSelEnd = xToSample(ImPlot::GetPlotMousePos().x);
        }
      }
      if (draggingOverview && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        draggingOverview = false;
        const size_t lo = std::min(state.svOverviewSelStart, state.svOverviewSelEnd);
        const size_t hi = std::max(state.svOverviewSelStart, state.svOverviewSelEnd);
        if (hi > lo) {
          openSelectionRequested = true;
          openSelectionLo = lo;
          openSelectionHi = hi;
        } else {
          // A plain click is "seek here" rather than a zero-length section.
          state.svOverviewSelectionActive = false;
          state.seekSignalViewer(lo);
        }
      }

      // Selected span (updated above so the live drag is visible).
      if (state.svOverviewSelectionActive) {
        double s0 = static_cast<double>(state.svOverviewSelStart) / rateHz;
        double s1 = static_cast<double>(state.svOverviewSelEnd) / rateHz;
        ImPlot::SetNextLineStyle(ImVec4(0.2f, 0.9f, 1.0f, 0.9f), 1.2f);
        ImPlot::PlotInfLines("##sv_sel_lo", &s0, 1);
        ImPlot::SetNextLineStyle(ImVec4(0.2f, 0.9f, 1.0f, 0.9f), 1.2f);
        ImPlot::PlotInfLines("##sv_sel_hi", &s1, 1);
      }

      // Current window: dim line at its oldest sample, bright line at the
      // playhead/newest sample (the right edge that moves through the file).
      double pStart = static_cast<double>(viewStart) / rateHz;
      double pHead = static_cast<double>(state.svPlayheadSample) / rateHz;
      ImPlot::SetNextLineStyle(ImVec4(1.0f, 0.85f, 0.2f, 0.35f), 1.0f);
      ImPlot::PlotInfLines("##sv_window_start", &pStart, 1);
      ImPlot::SetNextLineStyle(ImVec4(1.0f, 0.85f, 0.2f, 0.9f), 1.5f);
      ImPlot::PlotInfLines("##sv_playhead", &pHead, 1);

      ImPlot::EndPlot();
    }
    ImGui::PopID();

    // Opening after EndPlot keeps the jump out of the middle of the plot's
    // own draw pass (it rebuilds the time-domain window shown elsewhere).
    if (openSelectionRequested) openSignalViewerRange(state, openSelectionLo, openSelectionHi, rateHz);

    if (state.svOverviewSelectionActive) {
      size_t lo = std::min(state.svOverviewSelStart, state.svOverviewSelEnd);
      size_t hi = std::max(state.svOverviewSelStart, state.svOverviewSelEnd);
      hi = std::min(hi, total - 1);
      lo = std::min(lo, hi);
      const size_t span = hi - lo + 1;

      ImGui::Text("Selected: %s .. %s (%s, %zu samples)", formatSeconds(static_cast<double>(lo) / rateHz).c_str(),
                  formatSeconds(static_cast<double>(hi) / rateHz).c_str(),
                  formatSeconds(static_cast<double>(span) / rateHz).c_str(), span);

      // Stats only need recomputing when the selection itself changes --
      // scanning a multi-million-sample span every frame would be wasteful.
      struct SelectionStatsCache {
        const void* source = nullptr;
        size_t lo = 0;
        size_t hi = 0;
        size_t total = 0;
        bool valid = false;
        TimeDomainStats stats;
      };
      static SelectionStatsCache cache;
      if (!cache.valid || cache.source != state.svSource.get() || cache.lo != lo || cache.hi != hi ||
          cache.total != total) {
        cache.source = state.svSource.get();
        cache.lo = lo;
        cache.hi = hi;
        cache.total = total;
        cache.stats = computeTimeDomainStats(data.data() + lo, span);
        cache.valid = true;
      }
      ImGui::TextDisabled("Peak %.1f dBFS   RMS %.1f dBFS   Crest %.1f dB", cache.stats.peakDbFs,
                          cache.stats.rmsDbFs, cache.stats.crestFactorDb);

      // Dragging already opened the range; this button re-opens it after
      // e.g. scrolling elsewhere, without re-dragging the same span.
      if (ImGui::Button("Open selection")) openSignalViewerRange(state, lo, hi, rateHz);
      ImGui::SameLine();
      if (ImGui::Button("Clear selection")) state.svOverviewSelectionActive = false;
    } else {
      ImGui::TextDisabled(
          "Drag with the left mouse button on the amplitude overview to select and open that section; a click "
          "just seeks there.");
    }
  }
}

} // namespace

void drawSignalViewerControlContents(AppState& state) {
  ImGui::TextDisabled("Preview, resample, and save IQ files -- no device connection needed.");
  ImGui::Separator();

  ImGui::InputText("File path", state.svFilePathBuffer, sizeof(state.svFilePathBuffer));
  ImGui::SameLine();
  bool browseClicked = ImGui::Button("Browse...");
  ImGui::Checkbox("Loop preview", &state.svLoop);
  ImGui::TextDisabled(
      "Formats: .cf32/.fc32 (float32 IQ), .ci16/.sc16 (int16 IQ), .wav (PCM16), .sigmf-data/.sigmf-meta (SigMF)");

  // Raw formats don't carry their own sample rate -- same manual-entry
  // pattern as TX Control's file source (see fileSourceRateHz there), except
  // there's no device rate to compare against since this mode never
  // transmits/receives anything.
  ImGui::Checkbox("Resample on load", &state.svResampleEnabled);
  FrequencyInputHz("File sample rate", &state.svSourceRateHz, &state.svSourceRateUnit);
  if (state.svResampleEnabled) {
    ImGui::SetNextItemWidth(140.0f);
    ImGui::InputDouble("Resample coefficient", &state.svResampleCoefficient, 0.0, 0.0, "%.6g");
    state.svResampleCoefficient = std::max(state.svResampleCoefficient, 1e-6);
    double resultingRateHz = state.svSourceRateHz * state.svResampleCoefficient;
    ImGui::TextDisabled("Resulting rate: %s", formatHz(resultingRateHz).c_str());
  }

  // Loading (and especially resampling -- a sinc convolution over the whole
  // file, easily seconds for a large file or a large ratio) used to run
  // directly in this button handler and freeze the whole GUI with no
  // feedback until it finished. AsyncIqLoadJob runs it on a background
  // thread instead; Load just starts the job and this frame (and every
  // frame after, via the progress bar below) moves on.
  static AsyncIqLoadJob loadJob;
  bool jobRunning = loadJob.running();

  ImGui::BeginDisabled(jobRunning);
  if (ImGui::Button("Load")) {
    loadJob.start(state.svFilePathBuffer, state.svResampleEnabled, state.svSourceRateHz, state.svResampleCoefficient);
  }
  ImGui::EndDisabled();

  if (loadJob.finished()) {
    AsyncIqLoadJob::Result result = loadJob.take();
    if (result.success) {
      state.svSigmfInfo = result.sigmf;
      state.svCenterFreqHz = 0.0;
      if (result.sigmf && result.sigmf->hasSampleRate) {
        // See panel_tx.cpp's Load handler -- SigMF supplies the rate that
        // raw .cf32/.ci16 has no way to carry, so honor it over whatever was
        // last typed in.
        state.svSourceRateHz = result.sourceRateHz;
        state.log("SigMF: recovered sample rate " + formatHz(result.sourceRateHz));
      }
      if (result.sigmf && !result.sigmf->captures.empty() && result.sigmf->captures.front().hasFrequency) {
        state.svCenterFreqHz = result.sigmf->captures.front().frequencyHz;
      }
      state.svActiveRateHz = result.resultRateHz;
      if (state.svResampleEnabled) {
        state.log("Resampled IQ file from " + formatHz(result.sourceRateHz) + " to " + formatHz(result.resultRateHz) +
                   " (" + std::to_string(result.inputSampleCount) + " -> " + std::to_string(result.buffer.size()) +
                   " samples)");
      }

      state.svSource = std::make_shared<IQFileSource>(std::move(result.buffer), state.svLoop);
      state.svLoadedPath = state.svFilePathBuffer;
      state.svLoadError.clear();

      // Start the new recording at its beginning and rebuild both the
      // displayed window and the whole-file amplitude overview from it. The
      // playhead is the right edge of the window, so park it at the end of
      // the first full window (not at 0, which would show a single sample).
      const size_t totalSamples = state.svSource->totalSamples();
      state.svPlayheadSample =
          std::min<size_t>(AppState::kSignalViewerDefaultWindowSamples - 1, totalSamples - 1);
      state.svWindowSamples = AppState::kSignalViewerDefaultWindowSamples;
      state.svScrubbing = false;
      state.svOverviewSelectionActive = false;
      state.rebuildSignalViewerAmplitude();
      state.seekSignalViewer(state.svPlayheadSample);

      ++state.svSignalGeneration;
      state.log("Signal Viewer: loaded " + state.svLoadedPath + " (" +
                 std::to_string(state.svSource->totalSamples()) + " samples)");
    } else {
      state.svLoadError = result.errorMessage;
      state.svSource.reset();
      state.svLoadedPath.clear();
      state.svSigmfInfo.reset();
      state.svAmplitudeEnvelope.clear();
      state.svOverviewSelectionActive = false;
      state.log("Signal Viewer: load failed: " + state.svLoadError);
    }
  }

  bool loaded = state.svSource && state.svLoadedPath == state.svFilePathBuffer;
  if (jobRunning) {
    drawLoadProgressBar(loadJob);
  } else {
    ImGui::PushTextWrapPos(0.0f);
    if (loaded) {
      ImGui::TextColored(ImVec4(0.2f, 0.9f, 0.2f, 1.0f), "Loaded: %zu samples @ %s", state.svSource->totalSamples(),
                          formatHz(state.svActiveRateHz).c_str());
      if (state.svSigmfInfo) {
        const SigmfMeta& meta = *state.svSigmfInfo;
        if (!meta.hw.empty()) ImGui::TextDisabled("SigMF hw: %s", meta.hw.c_str());
        if (!meta.description.empty()) ImGui::TextDisabled("SigMF description: %s", meta.description.c_str());
        if (!meta.annotations.empty()) {
          ImGui::TextDisabled("SigMF annotations (%zu):", meta.annotations.size());
          for (const auto& ann : meta.annotations) {
            ImGui::BulletText("sample %llu (%llu samples)%s%s", static_cast<unsigned long long>(ann.sampleStart),
                               static_cast<unsigned long long>(ann.sampleCount), ann.label.empty() ? "" : "  ",
                               ann.label.c_str());
          }
        }
      }
    } else if (!state.svLoadError.empty()) {
      ImGui::TextColored(ImVec4(0.9f, 0.3f, 0.3f, 1.0f), "%s", state.svLoadError.c_str());
    } else {
      ImGui::TextDisabled("Not loaded -- click Load to preview the signal/spectrum.");
    }
    ImGui::PopTextWrapPos();

    if (loaded) {
      ImGui::SeparatorText("Timeline");
      drawSignalViewerTimeline(state);
    }
  }

  DrawIqFileBrowserPopup("Select IQ file##sv", browseClicked, state.svFilePathBuffer, sizeof(state.svFilePathBuffer));

  ImGui::Separator();
  ImGui::SeparatorText("Save");

  int format = static_cast<int>(state.svSaveFormat);
  ImGui::RadioButton("SigMF##svformat", &format, static_cast<int>(AppState::SvSaveFormat::Sigmf));
  ImGui::SameLine();
  ImGui::RadioButton("Raw CF32##svformat", &format, static_cast<int>(AppState::SvSaveFormat::Cf32Raw));
  state.svSaveFormat = static_cast<AppState::SvSaveFormat>(format);

  ImGui::InputText("Save path", state.svSavePathBuffer, sizeof(state.svSavePathBuffer));
  if (state.svSaveFormat == AppState::SvSaveFormat::Sigmf) {
    ImGui::TextDisabled("Writes <path>.sigmf-data + <path>.sigmf-meta (sample rate %s)",
                         formatHz(state.svActiveRateHz).c_str());
  } else {
    ImGui::TextDisabled("Raw interleaved float32 I/Q -- no sample rate stored");
  }
  ImGui::TextDisabled("Writes whatever is currently loaded above -- resample on load first if you want a converted rate.");

  ImGui::BeginDisabled(!loaded);
  if (ImGui::Button("Save")) {
    try {
      std::string path = state.svSavePathBuffer;
      const SampleBuffer& data = state.svSource->data();
      if (state.svSaveFormat == AppState::SvSaveFormat::Sigmf) {
        std::string basePath = sigmfBasePath(path);
        SigmfMeta meta;
        meta.sampleRateHz = state.svActiveRateHz;
        meta.hasSampleRate = true;
        meta.recorder = "IQ Forge";
        if (state.svCenterFreqHz != 0.0) {
          SigmfCapture cap;
          cap.frequencyHz = state.svCenterFreqHz;
          cap.hasFrequency = true;
          cap.datetime = isoTimestampNowUtc();
          meta.captures.push_back(cap);
        }
        saveSigmf(basePath, data.data(), data.size(), meta);
        state.log("Signal Viewer: saved SigMF to " + basePath + ".sigmf-data/.sigmf-meta");
      } else {
        saveIqFileCf32(path, data.data(), data.size());
        state.log("Signal Viewer: saved to " + path);
      }
    } catch (const std::exception& e) {
      state.log(std::string("Signal Viewer: save failed: ") + e.what());
    }
  }
  ImGui::EndDisabled();
}

} // namespace iqforge
