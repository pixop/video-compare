#pragma once

namespace difference_view {

enum class Mode { LegacyAbs, AbsLinear, AbsSqrt, SignedDiverging };

constexpr Mode cycle(const Mode mode, const bool forward) {
  switch (mode) {
    case Mode::LegacyAbs:
      return forward ? Mode::AbsLinear : Mode::SignedDiverging;
    case Mode::AbsLinear:
      return forward ? Mode::AbsSqrt : Mode::LegacyAbs;
    case Mode::AbsSqrt:
      return forward ? Mode::SignedDiverging : Mode::AbsLinear;
    case Mode::SignedDiverging:
      return forward ? Mode::LegacyAbs : Mode::AbsSqrt;
  }

  return Mode::LegacyAbs;
}

}  // namespace difference_view
