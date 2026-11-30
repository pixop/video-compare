#pragma once

namespace hdr_luminance_waveform {

// 0 = serial (default production). 2..4 = prototype row slices when work is large enough.
int configured_waveform_row_slices();

// Effective slices for a scan (0/1 => serial), accounting for row count and CPU budget.
int effective_waveform_row_slices(const int sample_rows, const int sample_width);

}  // namespace hdr_luminance_waveform