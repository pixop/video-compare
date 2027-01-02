#pragma once
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <array>
#include <atomic>
#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include "controls.h"
#include "conversion_geometry.h"
#include "core_types.h"
#include "difference_view.h"
#include "font_selection.h"
#include "hdr_color.h"
#include "hdr_native_fp16_upload.h"
#include "hdr_output.h"
#include "hud_text_cache.h"
#include "overlay_colors.h"
#include "row_workers.h"
#include "scope_window.h"
#include "split_texture_upload_cache.h"
#include "string_utils.h"
#include "video_filter_state.h"
extern "C" {
#include <libavutil/frame.h>
}

namespace MetadataProperties {
constexpr const char* RESOLUTION = "Resolution";
constexpr const char* SAMPLE_ASPECT_RATIO = "Sample Aspect Ratio";
constexpr const char* DISPLAY_ASPECT_RATIO = "Display Aspect Ratio";
constexpr const char* DURATION = "Duration";
constexpr const char* FRAME_RATE = "Frame Rate";
constexpr const char* FIELD_ORDER = "Field Order";
constexpr const char* CODEC = "Codec";
constexpr const char* HARDWARE_ACCELERATION = "Hardware Acceleration";
constexpr const char* PIXEL_FORMAT = "Pixel Format";
constexpr const char* COLOR_SPACE = "Color Space";
constexpr const char* COLOR_PRIMARIES = "Color Primaries";
constexpr const char* TRANSFER_CURVE = "Transfer Curve";
constexpr const char* COLOR_RANGE = "Color Range";
constexpr const char* CONTAINER = "Container";
constexpr const char* FILE_SIZE = "File Size";
constexpr const char* BIT_RATE = "Bit Rate";
constexpr const char* FILTERS = "Filters";

constexpr const char* const ALL[] = {
    RESOLUTION,
    SAMPLE_ASPECT_RATIO,
    DISPLAY_ASPECT_RATIO,

    DURATION,
    FRAME_RATE,
    FIELD_ORDER,

    CODEC,
    HARDWARE_ACCELERATION,

    PIXEL_FORMAT,
    COLOR_SPACE,
    COLOR_PRIMARIES,
    TRANSFER_CURVE,
    COLOR_RANGE,

    CONTAINER,
    FILE_SIZE,
    BIT_RATE,
    FILTERS,
};

constexpr size_t COUNT = sizeof(ALL) / sizeof(ALL[0]);

const size_t LONGEST = ConstexprStringUtils::longest_string_length<COUNT>(ALL);
}  // namespace MetadataProperties

struct VideoMetadata {
  std::map<std::string, std::string> properties;

  std::string get(const std::string& key, const std::string& default_value = "N/A") const {
    auto it = properties.find(key);
    return it != properties.end() ? it->second : default_value;
  }

  void set(const std::string& key, const std::string& value) { properties[key] = value; }
};

template <int Bpc>
struct BitDepthTraits;

struct SDL {
  SDL();
  ~SDL();
};

class Vector2D {
 public:
  Vector2D(float px, float py) : x_(px), y_(py) {}

  float x() const { return x_; }

  float y() const { return y_; }

  Vector2D operator+(const Vector2D& v) const { return Vector2D(x_ + v.x_, y_ + v.y_); }

  Vector2D operator-(const Vector2D& v) const { return Vector2D(x_ - v.x_, y_ - v.y_); }

  Vector2D operator*(const Vector2D& v) const { return Vector2D(x_ * v.x_, y_ * v.y_); }

  Vector2D operator/(const Vector2D& v) const { return Vector2D(x_ / v.x_, y_ / v.y_); }

  Vector2D operator+(const float scalar) const { return Vector2D(x_ + scalar, y_ + scalar); }

  Vector2D operator-(const float scalar) const { return Vector2D(x_ - scalar, y_ - scalar); }

  Vector2D operator*(const float scalar) const { return Vector2D(x_ * scalar, y_ * scalar); }

  Vector2D operator/(const float scalar) const { return Vector2D(x_ / scalar, y_ / scalar); }

  friend std::ostream& operator<<(std::ostream& os, const Vector2D& v) { return os << "(" << v.x_ << ", " << v.y_ << ")"; }

 private:
  float x_, y_;
};

struct PendingCropRequest {
  SDL_Rect rect{0, 0, 0, 0};
  bool valid{false};
  bool clear_requested{false};

  bool apply_left{false};
  bool apply_right{false};
  size_t right_target_index{0};
  bool swap_left_right{false};
};

class Display {
 public:
  enum class Mode { Split, VStack, HStack };
  enum class MetricsRequest { None, Frame, Buffer, Capture };
  enum class Loop { Off, ForwardOnly, PingPong };
  enum class AspectLockMode { Off, Window, Content };
  enum class AspectViewMode { Stretch, Original, Dynamic, Preset16x9, Preset4x3, Preset1x1, Count };
  using DiffMode = difference_view::Mode;

  struct AbsoluteSeek {
    int64_t pts{AV_NOPTS_VALUE};  // Exact comparison time, in microseconds.
    float fraction{};             // May include a rounding allowance for the demuxer.
  };

  std::string mode_to_string(const Mode& mode) {
    switch (mode) {
      case Mode::Split:
        return "split";
      case Mode::VStack:
        return "vstack";
      case Mode::HStack:
        return "hstack";
      default:
        return "unknown";
    }
  }

  std::string aspect_lock_mode_to_string(const AspectLockMode& mode) {
    switch (mode) {
      case AspectLockMode::Off:
        return "off";
      case AspectLockMode::Window:
        return "window";
      case AspectLockMode::Content:
        return "content";
      default:
        return "unknown";
    }
  }

  std::string aspect_view_mode_to_string(const AspectViewMode& mode) {
    switch (mode) {
      case AspectViewMode::Stretch:
        return "stretch";
      case AspectViewMode::Original:
        return "original";
      case AspectViewMode::Dynamic:
        return "dynamic";
      case AspectViewMode::Preset16x9:
        return "16:9";
      case AspectViewMode::Preset4x3:
        return "4:3";
      case AspectViewMode::Preset1x1:
        return "1:1";
      case AspectViewMode::Count:
      default:
        return "unknown";
    }
  }

 private:
  const int display_number_;
  Mode mode_;
  const bool fit_window_to_usable_bounds_;
  const bool high_dpi_allowed_;

  const float ui_scale_;
  const FontSelection font_selection_;
  EmbeddedFont active_embedded_font_{EmbeddedFont::SourceCodePro};

  const AspectLockMode aspect_lock_mode_;
  AspectViewMode aspect_view_mode_;

  const bool use_10_bpc_;
  const bool hdr_analysis_;
  hdr_output::Options hdr_options_;
  const hdr_output::Inputs hdr_inputs_;
  const float hdr_text_boost_;
  overlay::Colors overlay_colors_;

  const hdr_color::InputSettings& active_right_hdr_input() const;

  float scrgb_content_white_nits_{hdr_color::platform_scrgb_content_white_nits()};
  hdr_output::NativeHdrStatus native_hdr_status_;

  bool native_output() const { return native_hdr_status_.use_native_texture(hdr_options_.mode); }

  bool hdr_preview_active() const { return hdr_analysis_ && !native_output(); }

  bool fast_input_alignment_;
  bool bilinear_texture_filtering_;
  const ConversionFit conversion_fit_;
  int video_width_;
  int video_height_;
  const double duration_;

  // SDL renderer drawable dimensions in physical pixels.
  // Can differ from window_width_/window_height_ on high-DPI displays.
  int drawable_width_;
  int drawable_height_;

  // Full SDL window dimensions (container area, including any letterbox/pillarbox margins).
  int window_width_;
  int window_height_;

  // Video content viewport inside the window in *window coordinates*.
  // In regular windowed mode this normally matches the full window.
  // In fullscreen-like states this can be centered and smaller than the full
  // window to preserve content aspect ratio without stretching.
  SDL_Rect content_window_{0, 0, 0, 0};

  // Scale from window coordinates to drawable pixel coordinates.
  float drawable_to_window_width_factor_;
  float drawable_to_window_height_factor_;

  // Scale from content-window coordinates to video-layout coordinates.
  // (layout is split/vstack/hstack space, not per-side source coordinates)
  float video_to_window_width_factor_;
  float video_to_window_height_factor_;

  // UI text scale derived from drawable/window density.
  float font_scale_;

  // Stored window aspect ratio used by AspectLockMode::Window.
  float window_aspect_ratio_{1.0F};

  // Last known effective DAR of the currently displayed reference (original left-input) frame.
  // Updated from possibly_refresh() even when AspectViewMode::Dynamic is inactive.
  bool has_reference_display_aspect_{false};
  AVRational reference_display_aspect_{1, 1};

  // Last displayed visual-left/right pre-canvas (content) size. Visual order
  // follows Swap; ref_dar stays the original left-input (seek master).
  std::pair<int, int> visual_left_pre_canvas_size_{0, 0};
  std::pair<int, int> visual_right_pre_canvas_size_{0, 0};

  // Last size we programmatically forced (used to avoid resize feedback loops).
  std::array<int, 2> last_forced_window_size_{{-1, -1}};

  // Initial window size captured at startup (restore with Ctrl+W).
  std::array<int, 2> startup_window_size_{{-1, -1}};

  // User-saved window size snapshot (save: Ctrl+Shift+W, restore: Shift+W).
  std::array<int, 2> saved_window_size_{{-1, -1}};

  // Windowed size to restore when exiting fullscreen.
  std::array<int, 2> windowed_size_before_fullscreen_{{-1, -1}};

  bool show_help_{false};
  bool show_metadata_{false};
  std::atomic_bool quit_{false};

  bool play_{true};
  Loop buffer_play_loop_mode_{Loop::Off};
  bool buffer_play_forward_{true};

  bool swap_left_right_{false};
  bool zoom_left_{false};
  bool zoom_right_{false};
  bool show_left_{true};
  bool show_right_{true};
  bool show_hud_{true};

  bool start_in_fullscreen_{false};
  bool is_fullscreen_{false};
  bool subtraction_mode_{false};
  bool pending_verbose_print_{false};
  const std::string nearest_seek_blocker_;

  float seek_relative_{0.0F};
  AbsoluteSeek absolute_seek_;
  int frame_buffer_offset_delta_{0};
  int frame_navigation_delta_{0};
  int keyframe_navigation_delta_{0};
  int shift_right_frames_{0};

  bool save_image_frames_{false};
  bool print_mouse_position_and_color_{false};

  const MetricShortcuts metric_shortcuts_;
  MetricsRequest metrics_request_{MetricsRequest::None};
  bool metrics_padding_warned_{false};

  bool mouse_is_inside_window_{false};

  float playback_speed_level_{0.0F};
  float playback_speed_factor_{1.0F};
  bool tick_playback_{false};
  bool possibly_tick_playback_{false};
  bool show_fps_{false};

  // Subtraction mode settings
  DiffMode diff_mode_{DiffMode::AbsLinear};
  bool diff_luma_only_{false};

  // Scope windows toggle requests
  std::array<bool, ScopeWindow::kNumScopes> toggle_scope_window_requested_{{false, false, false}};

  // Rectangle selection state
  enum class SelectionState { None, Started, Completed };
  enum class CropTargetSide { Undefined, Left, Right, Both };

  SelectionState selection_state_{SelectionState::None};
  Vector2D selection_start_{0.0F, 0.0F};
  Vector2D selection_end_{0.0F, 0.0F};
  bool selection_wrap_{false};
  bool save_selected_area_{false};

  bool crop_mode_{false};
  CropTargetSide crop_target_side_{CropTargetSide::Undefined};
  PendingCropRequest pending_crop_request_;
  PendingCropCopy pending_crop_copy_;
  PendingCropClear pending_crop_clear_;

  bool input_received_{true};

  int64_t previous_left_frame_pts_{0};
  int64_t previous_right_frame_pts_{0};
  std::string previous_left_frame_key_;
  std::string previous_right_frame_key_;

  bool timer_based_update_performed_{false};
  Uint64 last_timer_update_{0};

  float global_zoom_level_{0.0F};
  float global_zoom_factor_{1.0F};
  Vector2D move_offset_{0.0F, 0.0F};
  Vector2D global_center_{0.5F, 0.5F};

  SDL sdl_;
  TTF_Font* small_font_{nullptr};
  TTF_Font* big_font_{nullptr};

  SDL_Cursor* normal_mode_cursor_;
  SDL_Cursor* pan_mode_cursor_;
  SDL_Cursor* selection_mode_cursor_;

  uint8_t* diff_buffer_{nullptr};
  uint32_t* left_buffer_{nullptr};
  hdr_native_fp16_upload::StagingBuffer hdr_staging_;
  std::vector<uint32_t> preview_staging_;
  hdr_color::SdrUploadLut sdr_hdr_upload_lut_;
  uint32_t* right_buffer_{nullptr};

  std::array<uint8_t*, 3> diff_planes_;
  std::array<uint32_t*, 3> left_planes_;
  std::array<uint32_t*, 3> right_planes_;
  std::array<size_t, 3> diff_pitches_;

  struct SideUIState {
    SDL_Texture* text_texture{nullptr};
    int text_width{0};
    int text_height{0};
    std::string file_stem;
  };
  std::array<SideUIState, 2> side_ui_;

  int border_extension_;
  int double_border_extension_;
  int line1_y_;
  int line2_y_;
  int middle_y_;
  int max_text_width_;

  std::string pending_message_;
  Uint64 message_shown_at_{0};
  SDL_Texture* message_texture_{nullptr};
  int message_width_;
  int message_height_;

  SDL_Window* window_;
  SDL_Renderer* renderer_;
  SDL_Texture* video_texture_{nullptr};

  bool split_cache_active_{false};
  SplitTextureUploadCache split_texture_upload_cache_;

  std::vector<SDL_Rect> progress_bright_rects_;
  std::vector<SDL_Rect> progress_dark_rects_;
  bool batch_progress_dots_{false};

  enum class HudLabel : size_t { LeftPosition, RightPosition, SeekTarget, ZoomFactor, PlaybackSpeed, BufferCount, NativeHdrDisplayWarning, Count };
  std::array<HudTextCache, static_cast<size_t>(HudLabel::Count)> hud_text_caches_;

  SDL_Event event_;
  int mouse_x_{0};
  int mouse_y_{0};
  float wheel_sensitivity_;

  int saved_image_number_{1};
  int saved_selected_image_number_{1};

  std::vector<SDL_Texture*> metadata_textures_;
  int metadata_total_height_{0};
  float metadata_table_width_{0.0F};
  int metadata_y_offset_{0};

  VideoMetadata left_metadata_;
  VideoMetadata right_metadata_;
  bool last_swap_left_right_state_{false};
  bool metadata_dirty_{true};

  Side displayed_left_side_{LEFT};
  Side displayed_right_side_{RIGHT};
  size_t num_right_videos_{1};
  size_t active_right_index_{0};

  std::string left_file_name_;
  std::string right_file_name_;
  std::string last_window_title_;

  std::vector<SDL_Texture*> help_textures_;
  int help_total_height_{0};
  int help_y_offset_{0};

  // Thread pool for parallel processing
  RowWorkers row_workers_;

  void print_verbose_info();

  void clear_hud_text_caches();
  const HudTextCache& cached_hud_text(HudLabel label, const std::string& text, SDL_Color color, TTF_Font* font = nullptr, int wrap_width = 0);

  void rebuild_fonts();
  void rebuild_font_dependent_ui();
  bool resolve_embedded_font_for_current_labels();
  void update_hud_text_layout();
  void rebuild_side_ui_textures();
  void rebuild_help_textures();
  void clamp_overlay_offsets();

  bool detect_fullscreen_like_state() const;
  float compute_content_aspect_ratio() const;
  float compute_active_content_aspect_ratio() const;
  Vector2D video_layout_size() const;
  std::array<int, 2> compute_mode_switch_target_window_size() const;
  void update_content_window_layout();
  void apply_window_size_and_relayout(int target_w, int target_h, bool force_layout_refresh);
  void fit_window_to_current_video_view();

  void set_fullscreen(bool fullscreen);
  void resize_window_for_mode_switch();
  void handle_window_resize(bool reset_forced_size_guard = false, bool force_layout_refresh = false);
  void recreate_video_texture_for_current_mode();

  void convert_to_packed_10_bpc(std::array<uint8_t*, 3> in_planes, std::array<size_t, 3> in_pitches, std::array<uint32_t*, 3> out_planes, std::array<size_t, 3> out_pitches, const SDL_Rect& roi);
  void upload_native_hdr_video(const AVFrame& left, const AVFrame& right, const SDL_Rect& left_roi, const SDL_Rect& right_roi, const SDL_Rect& right_destination);
  void upload_hdr_preview(const AVFrame& left, const AVFrame& right, const SDL_Rect& left_roi, const SDL_Rect& right_roi, const SDL_Rect& right_destination);
  bool reject_native_hdr_scope(const ScopeWindow::Type type);

  void update_difference(std::array<uint8_t*, 3> planes_left, std::array<size_t, 3> pitches_left, std::array<uint8_t*, 3> planes_right, std::array<size_t, 3> pitches_right, int split_x);

  template <int Bpc>
  float calculate_frame_p99(const typename BitDepthTraits<Bpc>::P* plane_left, const typename BitDepthTraits<Bpc>::P* plane_right, const size_t pitch_left, const size_t pitch_right, const int width_right) const;

  template <int Bpc>
  void process_difference_planes(
      const typename BitDepthTraits<Bpc>::P* plane_left0,
      const typename BitDepthTraits<Bpc>::P* plane_right0,
      typename BitDepthTraits<Bpc>::P* plane_difference0,
      const size_t pitch_left,
      const size_t pitch_right,
      const size_t pitch_difference,
      const int width_right,
      const float diff_max) const;

  void save_image_frames(const AVFrame* left_frame, const AVFrame* right_frame);
  AVFrame* capture_native_hdr_screenshot();

  inline int static round(const float value) { return static_cast<int>(std::round(value)); }

  SDL_FRect video_rect_to_drawable_transform(const SDL_FRect& rect) const {
    const float width_scale = drawable_to_window_width_factor_ / video_to_window_width_factor_;
    const float height_scale = drawable_to_window_height_factor_ / video_to_window_height_factor_;

    const float x_offset = static_cast<float>(content_window_.x) * drawable_to_window_width_factor_;
    const float y_offset = static_cast<float>(content_window_.y) * drawable_to_window_height_factor_;

    return {x_offset + rect.x * width_scale, y_offset + rect.y * height_scale, rect.w * width_scale, rect.h * height_scale};
  }

  void render_text(int x, int y, SDL_Texture* texture, int texture_width, int texture_height, int border_extension, bool left_adjust);

  void render_progress_dots(const float position, const float progress, const bool is_top);

  SDL_Surface* render_pending_message() const;
  SDL_Surface* render_text_with_fallback(const std::string& text);

  void apply_video_texture_filter();
  void update_texture(const SDL_Rect* rect, const void* pixels, int pitch, const std::string& message);

  int round_and_clamp(const float value);

  const std::array<int, 3> get_rgb_pixel(uint8_t* rgb_plane, const size_t pitch, const int x, const int y);
  const std::array<int, 3> convert_rgb_to_yuv(const std::array<int, 3> rgb, const AVPixelFormat rgb_format, const AVColorSpace color_space, const AVColorRange color_range);

  std::string format_pixel(const std::array<int, 3>& rgb);
  std::string get_and_format_rgb_yuv_pixel(uint8_t* rgb_plane, const size_t pitch, const AVFrame* frame, const int x, const int y);

  void print_sdr_metrics(const AVFrame* left, const AVFrame* right);
  void print_native_hdr_metrics(const AVFrame* left, const AVFrame* right);

  float* rgb_to_grayscale(const uint8_t* plane, const size_t pitch, const int width, const int height);

  float compute_ssim_block(const float* left_plane, const float* right_plane, const int width, const int x_offset, const int y_offset, const int block_size);
  std::string compute_ssim(const float* left_plane, const float* right_plane, const int width, const int height);

  std::string compute_psnr(const float* left_plane, const float* right_plane, const int width, const int height);

  void render_help();
  void render_metadata_overlay();
  void refresh_display_side_mapping();
  void build_metadata_textures(const VideoMetadata& left, const VideoMetadata& right);
  void update_window_title_with_current_roi();
  void ensure_metadata_textures_current();

  SDL_Rect get_left_selection_rect() const;
  Vector2D wrap_to_left_frame(const Vector2D& video_position) const;
  void refresh_selection_end_from_mouse();
  void on_view_transform_changed();

  void draw_selection_rect();
  void possibly_save_selected_area(const AVFrame* left_frame, const AVFrame* right_frame);
  void possibly_apply_crop();
  void commit_crop_selection_for_copy();
  void save_selected_area(const AVFrame* left_frame, const AVFrame* right_frame, const SDL_Rect& selection_rect);

  float compute_zoom_factor(const float zoom_level) const;
  Vector2D compute_relative_move_offset(const Vector2D& zoom_point, const float zoom_factor) const;
  void update_zoom_factor_and_move_offset(const float zoom_factor);
  void update_zoom_factor(const float zoom_factor);
  void update_move_offset(const Vector2D& move_offset);

  struct ZoomRect {
    Vector2D start;
    Vector2D end;
    Vector2D size;
    float zoom_factor;
  };
  ZoomRect compute_zoom_rect() const;
  Vector2D window_to_video_position(const int window_x_position, const int window_y_position, const ZoomRect& zoom_rect, const bool floor_result = true) const;
  SDL_FRect video_to_zoom_space(const SDL_Rect& video_rect, const ZoomRect& zoom_rect) const;

  void update_playback_speed(const float playback_speed_level_delta);

 public:
  Display(
      const int display_number,
      const Mode mode,
      const bool verbose,
      std::string nearest_seek_blocker,
      const bool fit_window_to_usable_bounds,
      const bool high_dpi_allowed,
      const float ui_scale,
      const FontSelection& font_selection,
      const AspectLockMode aspect_lock_mode,
      const AspectViewMode aspect_view_mode,
      const bool use_10_bpc,
      const bool native_hdr,
      const bool fast_input_alignment,
      const bool bilinear_texture_filtering,
      const ConversionFit conversion_fit,
      const std::tuple<int, int> window_size,
      const unsigned width,
      const unsigned height,
      const double duration,
      const float wheel_sensitivity,
      const bool start_in_subtraction_mode,
      const bool start_in_fullscreen,
      const std::string& left_file_name,
      const std::string& right_file_name,
      hdr_output::Inputs hdr_inputs = {},
      float hdr_text_boost = overlay::kDefaultHdrTextBoost,
      hdr_output::Options hdr_options = {},
      MetricShortcuts metric_shortcuts = MetricShortcuts::FrameOnly);
  ~Display();

  // Reinitialize size-dependent rendering resources while preserving the SDL window.
  void reinitialize_video_dimensions(unsigned width, unsigned height);

  // Copy frame to display
  bool possibly_refresh(const AVFrame* left_frame, const AVFrame* right_frame, const std::string& current_total_browsable, const int64_t frame_duration);

  MetricsRequest metrics_request() const { return metrics_request_; }

  void clear_metrics_request() { metrics_request_ = MetricsRequest::None; }

  void print_builtin_metrics(const AVFrame* left, const AVFrame* right);

  // Set a pending message to be displayed
  void set_pending_message(const std::string& message);
  void sync_native_hdr_display_output(const hdr_output::NativeHdrStatus& status);
  void render_native_hdr_display_warning();

  // Notify the user with a message
  void notify_user(const std::string& message);

  // Bring focus back to the main window (avoid scope windows stealing keyboard focus)
  void focus_main_window();

  // Input model:
  // - The main loop centrally pumps SDL events (single SDL_PollEvent loop).
  // - The main loop calls begin_input_frame(), then dispatches each event via handle_event().
  void begin_input_frame();
  void reject_seek_requests();
  void handle_event(const SDL_Event& event);

  // Mark that *some* input/event occurred this frame (even if consumed by a scope window),
  // so the display refresh logic can behave the same as when Display used to poll events itself.
  void mark_input_received();

  bool get_quit() const;
  bool get_play() const;

  bool needs_timer_refresh() const { return timer_based_update_performed_; }

  Loop get_buffer_play_loop_mode() const;
  void set_buffer_play_loop_mode(const Loop& mode);
  bool get_buffer_play_forward() const;
  void toggle_buffer_play_direction();

  bool get_fast_input_alignment() const;
  bool get_swap_left_right() const;

  float get_seek_relative() const;
  AbsoluteSeek get_absolute_seek() const;
  int get_frame_buffer_offset_delta() const;
  int get_frame_navigation_delta() const;
  int get_keyframe_navigation_delta() const;
  int get_shift_right_frames() const;

  float get_playback_speed_factor() const;
  bool get_tick_playback() const;
  bool get_possibly_tick_playback() const;
  bool get_show_fps() const;

  void update_metadata(const VideoMetadata left_metadata, const VideoMetadata right_metadata);
  void update_right_video(const std::string& right_file_name, const VideoMetadata right_metadata);

  std::pair<SDL_Rect, SDL_Rect> get_visible_rois_in_single_frame_coordinates() const;
  SDL_Rect get_visible_roi_in_single_frame_coordinates() const;

  bool get_toggle_scope_window_requested(const ScopeWindow::Type type) const;

  PendingCropRequest get_and_clear_pending_crop_request();
  PendingCropCopy get_and_clear_pending_crop_copy();
  PendingCropClear get_and_clear_pending_crop_clear();

  // Multiple right video support
  void set_num_right_videos(const size_t num_right_videos);
  hdr_color::ReferencePair displayed_hdr_levels() const;
  size_t get_num_right_videos() const;
  size_t get_active_right_index() const;
  void set_active_right_index(size_t index);
};
