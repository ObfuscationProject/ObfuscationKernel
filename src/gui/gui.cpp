#include "ok/gui/module.hpp"
#include "ok/gui/paint.hpp"

#include <new>

namespace ok::gui
{
namespace
{

constexpr u32 desktop_background_color = theme::canvas;
constexpr u32 default_surface_color = theme::surface;
constexpr u32 frame_color = theme::border;
constexpr u32 title_frame_color = theme::accent;
constexpr u32 inactive_title_frame_color = theme::border;
constexpr u32 title_color = theme::subtle;
constexpr u32 inactive_title_color = theme::subtle;
constexpr u32 taskbar_color = theme::surface;
constexpr u32 taskbar_edge_color = theme::border;
constexpr u32 taskbar_button_color = theme::subtle;
constexpr u32 active_taskbar_button_color = theme::accent_soft;
constexpr u32 taskbar_launcher_color = theme::surface;
constexpr u32 taskbar_launcher_open_color = theme::subtle;
constexpr u32 taskbar_launcher_active_color = theme::accent_soft;
constexpr u32 taskbar_icon_foreground = theme::accent;
constexpr u32 shell_launcher_x = 6;
constexpr u32 file_manager_launcher_x = shell_launcher_x + taskbar_icon_size + 6;
constexpr u32 title_hit_height = theme::title_height;
constexpr u32 resize_hit_size = 8;
constexpr u32 minimum_surface_width = 40;
constexpr u32 minimum_surface_height = 28;
constexpr i32 window_control_top = 3;
constexpr i32 window_control_bottom = 8;
constexpr i32 window_close_right_min = 8;
constexpr i32 window_close_right_max = 13;
constexpr i32 window_maximize_right_min = 17;
constexpr i32 window_maximize_right_max = 22;
constexpr i32 window_minimize_right_min = 26;
constexpr i32 window_minimize_right_max = 31;

enum class WindowControl : u8
{
    none,
    minimize,
    maximize,
    close,
};

[[nodiscard]] i32 min_i32(i32 left, i32 right)
{
    return left < right ? left : right;
}

[[nodiscard]] i32 max_i32(i32 left, i32 right)
{
    return left > right ? left : right;
}

[[nodiscard]] i32 clamp_i32(i32 value, i32 low, i32 high)
{
    if (value < low)
    {
        return low;
    }
    if (value > high)
    {
        return high;
    }
    return value;
}

[[nodiscard]] u32 clamp_u32(u32 value, u32 low, u32 high)
{
    if (value < low)
    {
        return low;
    }
    if (value > high)
    {
        return high;
    }
    return value;
}

[[nodiscard]] WindowControl window_control_at(const SurfaceInfo& surface, i32 local_x, i32 local_y)
{
    if (local_x < 0 || local_y < window_control_top || local_y > window_control_bottom || surface.bounds.width < 34)
    {
        return WindowControl::none;
    }
    const auto right = static_cast<i32>(surface.bounds.width) - local_x;
    if (right >= window_close_right_min && right <= window_close_right_max)
    {
        return WindowControl::close;
    }
    if (right >= window_maximize_right_min && right <= window_maximize_right_max)
    {
        return WindowControl::maximize;
    }
    if (right >= window_minimize_right_min && right <= window_minimize_right_max)
    {
        return WindowControl::minimize;
    }
    return WindowControl::none;
}

[[nodiscard]] bool resize_hit(const SurfaceInfo& surface, i32 local_x, i32 local_y)
{
    if (surface.bounds.width < resize_hit_size || surface.bounds.height < resize_hit_size)
    {
        return false;
    }
    return local_x >= static_cast<i32>(surface.bounds.width - resize_hit_size)
           && local_y >= static_cast<i32>(surface.bounds.height - resize_hit_size);
}

[[nodiscard]] Rect minimized_bounds_for_index(usize index, Rect desktop)
{
    constexpr u32 width = 112;
    constexpr u32 height = taskbar_height > 4 ? taskbar_height - 4 : taskbar_height;
    const auto x = static_cast<i32>(taskbar_launcher_width + 4 + (index % max_gui_surfaces) * (width + 4));
    const auto y = static_cast<i32>(desktop.height > taskbar_height ? desktop.height - taskbar_height + 2 : 0);
    u32 clipped_width = width;
    if (x >= 0 && static_cast<u32>(x) + clipped_width > desktop.width)
    {
        clipped_width = desktop.width > static_cast<u32>(x) ? desktop.width - static_cast<u32>(x) : width;
    }
    return Rect{.x = x, .y = y, .width = clipped_width, .height = height};
}

[[nodiscard]] bool point_in_rect(u32 x, u32 y, u32 left, u32 top, u32 width, u32 height)
{
    return x >= left && y >= top && x < left + width && y < top + height;
}

[[nodiscard]] bool point_in_gui_rect(i32 x, i32 y, Rect bounds)
{
    return x >= bounds.x && y >= bounds.y && x < bounds.x + static_cast<i32>(bounds.width)
           && y < bounds.y + static_cast<i32>(bounds.height);
}

[[nodiscard]] bool shell_icon_pixel(u32 local_x, u32 local_y)
{
    if (local_x == 3 || local_x == 14 || local_y == 3 || local_y == 14)
    {
        return local_x >= 3 && local_x <= 14 && local_y >= 3 && local_y <= 14;
    }
    const bool prompt_top = local_x >= 6 && local_x <= 8 && local_y == 7;
    const bool prompt_mid = local_x >= 8 && local_x <= 10 && local_y == 8;
    const bool prompt_bottom = local_x >= 6 && local_x <= 8 && local_y == 9;
    const bool cursor = local_x >= 10 && local_x <= 13 && local_y == 11;
    return prompt_top || prompt_mid || prompt_bottom || cursor;
}

[[nodiscard]] bool file_manager_icon_pixel(u32 local_x, u32 local_y)
{
    const bool tab = local_x >= 3 && local_x <= 8 && local_y >= 4 && local_y <= 6;
    const bool body = local_x >= 3 && local_x <= 15 && local_y >= 7 && local_y <= 14;
    const bool border =
        (local_y == 7 && local_x >= 3 && local_x <= 15) || (local_y == 14 && local_x >= 3 && local_x <= 15)
        || (local_x == 3 && local_y >= 7 && local_y <= 14) || (local_x == 15 && local_y >= 7 && local_y <= 14);
    const bool handle = local_x >= 6 && local_x <= 12 && local_y == 10;
    return tab || border || handle || (body && ((local_x + local_y) % 7u == 0));
}

[[nodiscard]] bool task_monitor_icon_pixel(u32 local_x, u32 local_y)
{
    const bool frame = (local_x >= 3 && local_x <= 15 && (local_y == 4 || local_y == 14))
                       || (local_y >= 4 && local_y <= 14 && (local_x == 3 || local_x == 15));
    const bool cpu = local_x >= 6 && local_x <= 8 && local_y >= 9 && local_y <= 13;
    const bool io = local_x >= 10 && local_x <= 12 && local_y >= 7 && local_y <= 13;
    const bool pulse = (local_y == 8 && local_x >= 5 && local_x <= 6) || (local_y == 10 && local_x >= 7 && local_x <= 8)
                       || (local_y == 6 && local_x >= 9 && local_x <= 10)
                       || (local_y == 11 && local_x >= 11 && local_x <= 13);
    return frame || cpu || io || pulse;
}

[[nodiscard]] u32 taskbar_launcher_pixel_color(u32 height, u32 x, u32 y, TaskbarApp app, bool open, bool active)
{
    const auto taskbar_top = height > taskbar_height ? height - taskbar_height : 0;
    if (y < taskbar_top + 3 || y >= taskbar_top + 3 + taskbar_icon_size)
    {
        return 0;
    }

    u32 left = shell_launcher_x;
    if (app == TaskbarApp::file_manager)
    {
        left = file_manager_launcher_x;
    }
    else if (app == TaskbarApp::task_monitor)
    {
        left = task_monitor_launcher_x;
    }
    if (!point_in_rect(x, y, left, taskbar_top + 3, taskbar_icon_size, taskbar_icon_size))
    {
        return 0;
    }

    const auto local_x = x - left;
    const auto local_y = y - (taskbar_top + 3);
    u32 color = active ? taskbar_launcher_active_color : (open ? taskbar_launcher_open_color : taskbar_launcher_color);
    if (local_x == 0 || local_y == 0 || local_x + 1 == taskbar_icon_size || local_y + 1 == taskbar_icon_size)
    {
        color = open ? taskbar_edge_color : theme::border;
    }
    bool icon_pixel = shell_icon_pixel(local_x, local_y);
    if (app == TaskbarApp::file_manager)
    {
        icon_pixel = file_manager_icon_pixel(local_x, local_y);
    }
    else if (app == TaskbarApp::task_monitor)
    {
        icon_pixel = task_monitor_icon_pixel(local_x, local_y);
    }
    if (icon_pixel)
    {
        color = app == TaskbarApp::debug_shell ? taskbar_icon_foreground
                                               : (app == TaskbarApp::task_monitor ? 0xff44aa88u : 0xffffcc66u);
    }
    if (open && local_y + 2 >= taskbar_icon_size && local_x >= 5 && local_x <= 12)
    {
        color = active ? 0xffffcc66u : taskbar_edge_color;
    }
    return color;
}

[[nodiscard]] bool text_pixel(std::string_view text, u32 x, u32 y)
{
    if (y >= driver::BitmapFontRenderer::glyph_height)
    {
        return false;
    }
    const auto character = x / gui_glyph_width;
    const auto glyph_x = x % gui_glyph_width;
    if (character >= text.size() || glyph_x >= driver::BitmapFontRenderer::glyph_width)
    {
        return false;
    }
    return ((driver::BitmapFontRenderer::glyph_row(text[character], y)
             >> (driver::BitmapFontRenderer::glyph_width - 1 - glyph_x))
            & 1u)
           != 0;
}

[[nodiscard]] u32 desktop_pixel_color(u32 width, u32 height, u32 x, u32 y)
{
    const auto taskbar_top = height > taskbar_height ? height - taskbar_height : 0;
    if (y >= taskbar_top)
    {
        return y == taskbar_top ? theme::border : theme::surface;
    }
    if (y < 28)
    {
        if (x >= 16 && y >= 10 && text_pixel("KERNEL WORKSPACE", x - 16, y - 10))
        {
            return theme::text;
        }
        if (x >= width - 84 && y >= 10 && text_pixel("DIAGNOSTICS", x - (width - 84), y - 10))
        {
            return theme::muted;
        }
        return theme::surface;
    }
    const auto left = width > 320 ? (width - 320) / 2 : 0;
    if (x >= left && x < left + 320 && y >= 76 && y < 176)
    {
        if (y == 76 || y == 175 || x == left || x == left + 319)
        {
            return theme::border;
        }
        if (x >= left + 20 && y >= 94 && text_pixel("Kernel diagnostics", x - left - 20, y - 94))
        {
            return theme::text;
        }
        if (x >= left + 20 && y >= 116 && text_pixel("Inspect processes, devices and files.", x - left - 20, y - 116))
        {
            return theme::muted;
        }
        if (x >= left + 20 && y >= 143 && text_pixel("F12  TERMINAL      F1  FILES", x - left - 20, y - 143))
        {
            return theme::accent;
        }
        return theme::surface;
    }
    return theme::canvas;
}
} // namespace

GuiCompositor::~GuiCompositor()
{
    static_cast<void>(reset_surfaces());
}

Status GuiCompositor::start(driver::FramebufferDisplayDriver& display)
{
    if (state_ == GuiState::running)
    {
        return Status::busy("GUI compositor is already running");
    }
    if (auto status = reset_surfaces(); !status)
    {
        return status;
    }
    display_ = &display;
    state_ = GuiState::running;
    crash_reason_.clear();
    pointer_x_ = static_cast<i32>(display.mode().width / 2);
    pointer_y_ = static_cast<i32>(display.mode().height / 2);
    left_button_down_ = false;
    ++generation_;
    last_present_checksum_ = display_->checksum();
    return Status::success();
}

Status GuiCompositor::stop()
{
    if (auto status = reset_surfaces(); !status)
    {
        return status;
    }
    state_ = GuiState::stopped;
    last_present_checksum_ = 0;
    return Status::success();
}

Status GuiCompositor::simulate_crash(std::string_view reason)
{
    if (state_ != GuiState::running)
    {
        return Status::not_initialized("GUI compositor is not running");
    }
    state_ = GuiState::crashed;
    crash_reason_.clear();
    static_cast<void>(crash_reason_.assign(reason));
    return Status::success();
}

Status GuiCompositor::ensure_running() const
{
    if (state_ == GuiState::crashed)
    {
        return Status::fault("GUI compositor crashed");
    }
    if (state_ != GuiState::running || display_ == nullptr)
    {
        return Status::not_initialized("GUI compositor is not running");
    }
    return Status::success();
}

Status GuiCompositor::validate_bounds(Rect bounds) const
{
    if (bounds.width == 0 || bounds.height == 0)
    {
        return Status::invalid_argument("GUI surface has empty bounds");
    }
    if (bounds.width > max_gui_surface_width || bounds.height > max_gui_surface_height)
    {
        return Status::invalid_argument("GUI surface exceeds fixed backing store");
    }
    return Status::success();
}

Status GuiCompositor::reset_surfaces()
{
    while (!surfaces_.empty())
    {
        if (auto status = release_buffer(surfaces_[surfaces_.size() - 1].pixels.data()); !status)
        {
            return status;
        }
        static_cast<void>(surfaces_.pop_back());
    }
    shell_mode_ = GuiShellMode::kernel_shell;
    next_surface_id_ = 1;
    active_surface_id_ = 0;
    next_z_index_ = 1;
    dragging_surface_id_ = 0;
    resizing_surface_id_ = 0;
    pending_window_event_ = {};
    return {};
}

Rect GuiCompositor::work_area_bounds() const
{
    const auto mode = display_->mode();
    const auto height = shell_mode_ == GuiShellMode::kernel_shell && mode.height > taskbar_height
                            ? mode.height - taskbar_height
                            : mode.height;
    return Rect{.x = 0, .y = 0, .width = mode.width, .height = height};
}

bool GuiCompositor::app_window_exists(TaskbarApp app) const
{
    if (app == TaskbarApp::none)
    {
        return false;
    }
    for (const auto& surface : surfaces_)
    {
        if (surface.app == app)
        {
            return true;
        }
    }
    return false;
}

TaskbarApp GuiCompositor::active_app() const
{
    for (const auto& surface : surfaces_)
    {
        if (surface.id == active_surface_id_)
        {
            return surface.app;
        }
    }
    return TaskbarApp::none;
}

void GuiCompositor::focus_top_surface()
{
    const Surface* top = nullptr;
    for (const auto& surface : surfaces_)
    {
        if (!surface.visible || surface.window_state == WindowState::minimized)
        {
            continue;
        }
        if (top == nullptr || surface.z_index > top->z_index)
        {
            top = &surface;
        }
    }
    active_surface_id_ = top == nullptr ? SurfaceId{0} : top->id;
}

void GuiCompositor::record_window_event(WindowEventKind kind, SurfaceId id)
{
    pending_window_event_ = WindowEvent{.kind = kind, .surface_id = id};
    if (auto info = surface_info(id))
    {
        pending_window_event_.bounds = info.value().bounds;
    }
}

WindowEvent GuiCompositor::consume_window_event()
{
    const auto event = pending_window_event_;
    pending_window_event_ = {};
    return event;
}

Result<TaskbarApp> GuiCompositor::taskbar_launcher_at(i32 x, i32 y) const
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    if (shell_mode_ != GuiShellMode::kernel_shell)
    {
        return Status::not_found("kernel taskbar is not active");
    }
    if (x < 0 || y < 0)
    {
        return TaskbarApp::none;
    }
    const auto mode = display_->mode();
    const auto taskbar_top = mode.height > taskbar_height ? mode.height - taskbar_height : 0;
    const auto ux = static_cast<u32>(x);
    const auto uy = static_cast<u32>(y);
    if (uy < taskbar_top + 3 || uy >= taskbar_top + 3 + taskbar_icon_size)
    {
        return TaskbarApp::none;
    }
    if (point_in_rect(ux, uy, shell_launcher_x, taskbar_top + 3, taskbar_icon_size, taskbar_icon_size))
    {
        return TaskbarApp::debug_shell;
    }
    if (point_in_rect(ux, uy, file_manager_launcher_x, taskbar_top + 3, taskbar_icon_size, taskbar_icon_size))
    {
        return TaskbarApp::file_manager;
    }
    if (point_in_rect(ux, uy, task_monitor_launcher_x, taskbar_top + 3, taskbar_icon_size, taskbar_icon_size))
    {
        return TaskbarApp::task_monitor;
    }
    return TaskbarApp::none;
}

Result<usize> GuiCompositor::find_surface_index(SurfaceId id) const
{
    for (usize i = 0; i < surfaces_.size(); ++i)
    {
        if (surfaces_[i].id == id)
        {
            return i;
        }
    }
    return Status::not_found("GUI surface not found");
}

Result<SurfaceId> GuiCompositor::create_surface(Rect bounds, std::string_view title)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    if (auto status = validate_bounds(bounds); !status.ok())
    {
        return status;
    }
    if (surfaces_.full())
    {
        return Status::overflow("GUI surface table is full");
    }

    Surface slot{};
    slot.id = next_surface_id_;
    slot.bounds = bounds;
    slot.restore_bounds = bounds;
    slot.z_index = next_z_index_;
    if (auto status = slot.title.assign(title); !status)
    {
        return status;
    }
    auto storage = allocate_buffer();
    if (!storage)
    {
        return storage.status();
    }
    slot.pixels = {::new (storage.value()) u32[max_gui_surface_pixels], max_gui_surface_pixels};
    for (auto& pixel : slot.pixels)
    {
        pixel = default_surface_color;
    }
    if (auto status = surfaces_.push_back(slot); !status)
    {
        static_cast<void>(release_buffer(slot.pixels.data()));
        return status;
    }

    const auto id = slot.id;
    ++next_surface_id_;
    ++next_z_index_;
    active_surface_id_ = id;
    return id;
}

Status GuiCompositor::destroy_surface(SurfaceId id)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    if (auto status = release_buffer(surfaces_[index.value()].pixels.data()); !status)
    {
        return status;
    }
    if (dragging_surface_id_ == id)
    {
        dragging_surface_id_ = 0;
    }
    if (resizing_surface_id_ == id)
    {
        resizing_surface_id_ = 0;
    }
    if (active_surface_id_ == id)
    {
        active_surface_id_ = 0;
    }
    if (auto status = surfaces_.erase_at(index.value()); !status.ok())
    {
        return status;
    }
    if (active_surface_id_ == 0)
    {
        focus_top_surface();
    }
    return Status::success();
}

Status GuiCompositor::set_visible(SurfaceId id, bool visible)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    surface.visible = visible;
    if (!visible && active_surface_id_ == id)
    {
        active_surface_id_ = 0;
        focus_top_surface();
    }
    else if (visible && surface.window_state != WindowState::minimized)
    {
        active_surface_id_ = id;
    }
    return Status::success();
}

Status GuiCompositor::set_title(SurfaceId id, std::string_view title)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    return surfaces_[index.value()].title.assign(title);
}

Status GuiCompositor::set_surface_app(SurfaceId id, TaskbarApp app)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    surfaces_[index.value()].app = app;
    return Status::success();
}

Status GuiCompositor::set_surface_chrome(SurfaceId id, SurfaceChrome chrome)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    surfaces_[index.value()].chrome = chrome;
    return Status::success();
}

Status GuiCompositor::set_shell_mode(GuiShellMode mode)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    shell_mode_ = mode;
    return Status::success();
}

Status GuiCompositor::move_surface(SurfaceId id, i32 x, i32 y)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    surface.bounds.x = x;
    surface.bounds.y = y;
    if (surface.window_state == WindowState::normal)
    {
        surface.restore_bounds = surface.bounds;
    }
    return Status::success();
}

Status GuiCompositor::resize_surface(SurfaceId id, Rect bounds)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    if (auto status = validate_bounds(bounds); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    const auto old_bounds = surface.bounds;
    for (u32 y = 0; y < bounds.height; ++y)
    {
        for (u32 x = 0; x < bounds.width; ++x)
        {
            if (x >= old_bounds.width || y >= old_bounds.height)
            {
                surface.pixels[static_cast<usize>(y) * max_gui_surface_width + x] = default_surface_color;
            }
        }
    }
    surface.bounds = bounds;
    if (surface.window_state == WindowState::normal)
    {
        surface.restore_bounds = bounds;
    }
    record_window_event(WindowEventKind::resized, id);
    return Status::success();
}

Status GuiCompositor::raise_surface(SurfaceId id)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    surface.z_index = next_z_index_;
    ++next_z_index_;
    if (surface.visible && surface.window_state != WindowState::minimized)
    {
        active_surface_id_ = id;
    }
    return Status::success();
}

Status GuiCompositor::minimize_surface(SurfaceId id)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    if (surface.window_state == WindowState::normal)
    {
        surface.restore_bounds = surface.bounds;
    }
    auto desktop = desktop_bounds();
    if (!desktop)
    {
        return desktop.status();
    }
    surface.bounds = minimized_bounds_for_index(index.value(), desktop.value());
    surface.visible = true;
    surface.window_state = WindowState::minimized;
    surface.z_index = next_z_index_;
    ++next_z_index_;
    if (active_surface_id_ == id)
    {
        active_surface_id_ = 0;
        focus_top_surface();
    }
    record_window_event(WindowEventKind::minimized, id);
    return Status::success();
}

Status GuiCompositor::maximize_surface(SurfaceId id)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    if (surface.window_state == WindowState::normal)
    {
        surface.restore_bounds = surface.bounds;
    }
    surface.bounds = work_area_bounds();
    surface.visible = true;
    surface.window_state = WindowState::maximized;
    if (auto status = raise_surface(id); !status.ok())
    {
        return status;
    }
    record_window_event(WindowEventKind::maximized, id);
    return Status::success();
}

Status GuiCompositor::restore_surface(SurfaceId id)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    if (surface.window_state == WindowState::maximized || surface.window_state == WindowState::minimized)
    {
        surface.bounds = surface.restore_bounds;
    }
    surface.visible = true;
    surface.window_state = WindowState::normal;
    if (auto status = raise_surface(id); !status.ok())
    {
        return status;
    }
    record_window_event(WindowEventKind::restored, id);
    return Status::success();
}

Status GuiCompositor::close_surface(SurfaceId id)
{
    return destroy_surface(id);
}

Status GuiCompositor::set_pointer_position(i32 x, i32 y)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    const auto mode = display_->mode();
    pointer_x_ = clamp_i32(x, 0, static_cast<i32>(mode.width) - 1);
    pointer_y_ = clamp_i32(y, 0, static_cast<i32>(mode.height) - 1);
    return Status::success();
}

Status GuiCompositor::handle_mouse_delta(i32 delta_x, i32 delta_y, bool left_button)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    const auto mode = display_->mode();
    pointer_x_ = clamp_i32(pointer_x_ + delta_x, 0, static_cast<i32>(mode.width) - 1);
    pointer_y_ = clamp_i32(pointer_y_ + delta_y, 0, static_cast<i32>(mode.height) - 1);
    const auto taskbar_top = shell_mode_ == GuiShellMode::kernel_shell && mode.height > taskbar_height
                                 ? static_cast<i32>(mode.height - taskbar_height)
                                 : static_cast<i32>(mode.height);

    const bool pressed = left_button && !left_button_down_;
    const bool released = !left_button && left_button_down_;
    const bool pointer_changed = delta_x != 0 || delta_y != 0 || pressed || released;
    bool changed = false;

    if (released)
    {
        dragging_surface_id_ = 0;
        resizing_surface_id_ = 0;
    }

    if (pressed)
    {
        auto hit = surface_at(pointer_x_, pointer_y_);
        if (hit)
        {
            auto info = surface_info(hit.value());
            if (!info)
            {
                return info.status();
            }
            if (auto status = raise_surface(hit.value()); !status.ok())
            {
                return status;
            }
            changed = true;

            if (pointer_y_ >= taskbar_top)
            {
                dragging_surface_id_ = 0;
                resizing_surface_id_ = 0;
                if (info.value().window_state == WindowState::minimized)
                {
                    if (auto status = restore_surface(hit.value()); !status.ok())
                    {
                        return status;
                    }
                }
                left_button_down_ = left_button;
                return present();
            }

            const auto local_x = pointer_x_ - info.value().bounds.x;
            const auto local_y = pointer_y_ - info.value().bounds.y;
            if (info.value().window_state == WindowState::minimized)
            {
                dragging_surface_id_ = 0;
                resizing_surface_id_ = 0;
                if (auto status = restore_surface(hit.value()); !status.ok())
                {
                    return status;
                }
                left_button_down_ = left_button;
                return present();
            }
            if (info.value().chrome == SurfaceChrome::decorated)
            {
                switch (window_control_at(info.value(), local_x, local_y))
                {
                    case WindowControl::close:
                        dragging_surface_id_ = 0;
                        resizing_surface_id_ = 0;
                        record_window_event(WindowEventKind::close_request, hit.value());
                        left_button_down_ = left_button;
                        return present();
                    case WindowControl::maximize:
                        dragging_surface_id_ = 0;
                        resizing_surface_id_ = 0;
                        if (info.value().window_state == WindowState::maximized)
                        {
                            if (auto status = restore_surface(hit.value()); !status.ok())
                            {
                                return status;
                            }
                        }
                        else
                        {
                            if (auto status = maximize_surface(hit.value()); !status.ok())
                            {
                                return status;
                            }
                        }
                        left_button_down_ = left_button;
                        return present();
                    case WindowControl::minimize:
                        dragging_surface_id_ = 0;
                        resizing_surface_id_ = 0;
                        if (info.value().window_state == WindowState::maximized)
                        {
                            if (auto status = restore_surface(hit.value()); !status.ok())
                            {
                                return status;
                            }
                        }
                        else if (auto status = minimize_surface(hit.value()); !status.ok())
                        {
                            return status;
                        }
                        left_button_down_ = left_button;
                        return present();
                    case WindowControl::none:
                        break;
                }
            }

            if (info.value().chrome == SurfaceChrome::decorated && info.value().window_state == WindowState::normal
                && resize_hit(info.value(), local_x, local_y))
            {
                resizing_surface_id_ = hit.value();
            }
            else if (
                info.value().chrome == SurfaceChrome::decorated && info.value().window_state == WindowState::normal
                && local_y >= 0 && local_y < static_cast<i32>(title_hit_height)
            )
            {
                dragging_surface_id_ = hit.value();
                drag_offset_x_ = local_x;
                drag_offset_y_ = local_y;
            }
        }
    }

    if (left_button && dragging_surface_id_ != 0)
    {
        auto info = surface_info(dragging_surface_id_);
        if (info)
        {
            if (auto status =
                    move_surface(dragging_surface_id_, pointer_x_ - drag_offset_x_, pointer_y_ - drag_offset_y_);
                !status.ok())
            {
                return status;
            }
            changed = true;
        }
        else
        {
            dragging_surface_id_ = 0;
        }
    }

    if (left_button && resizing_surface_id_ != 0)
    {
        auto info = surface_info(resizing_surface_id_);
        if (info)
        {
            auto bounds = info.value().bounds;
            const auto requested_width =
                static_cast<u32>(max_i32(pointer_x_ - bounds.x + 1, static_cast<i32>(minimum_surface_width)));
            const auto requested_height =
                static_cast<u32>(max_i32(pointer_y_ - bounds.y + 1, static_cast<i32>(minimum_surface_height)));
            bounds.width = clamp_u32(requested_width, minimum_surface_width, max_gui_surface_width);
            bounds.height = clamp_u32(requested_height, minimum_surface_height, max_gui_surface_height);
            if (auto status = resize_surface(resizing_surface_id_, bounds); !status.ok())
            {
                return status;
            }
            changed = true;
        }
        else
        {
            resizing_surface_id_ = 0;
        }
    }

    left_button_down_ = left_button;
    return (changed || pointer_changed) ? present() : Status::success();
}

Status GuiCompositor::fill(SurfaceId id, u32 rgba)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    for (auto& pixel : surfaces_[index.value()].pixels)
    {
        pixel = rgba;
    }
    return Status::success();
}

Status GuiCompositor::fill_rect(SurfaceId id, Rect rect, u32 rgba)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    if (rect.width == 0 || rect.height == 0)
    {
        return Status::invalid_argument("GUI rectangle has empty bounds");
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    const auto right = rect.x + static_cast<i32>(rect.width);
    const auto bottom = rect.y + static_cast<i32>(rect.height);
    const auto clipped_left = max_i32(rect.x, 0);
    const auto clipped_top = max_i32(rect.y, 0);
    const auto clipped_right = min_i32(right, static_cast<i32>(surface.bounds.width));
    const auto clipped_bottom = min_i32(bottom, static_cast<i32>(surface.bounds.height));
    if (clipped_left >= clipped_right || clipped_top >= clipped_bottom)
    {
        return Status::success();
    }

    for (i32 y = clipped_top; y < clipped_bottom; ++y)
    {
        for (i32 x = clipped_left; x < clipped_right; ++x)
        {
            surface.pixels[static_cast<usize>(y) * max_gui_surface_width + static_cast<usize>(x)] = rgba;
        }
    }
    return Status::success();
}

Status GuiCompositor::put_pixel(SurfaceId id, u32 x, u32 y, u32 rgba)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    if (x >= surface.bounds.width || y >= surface.bounds.height)
    {
        return Status::invalid_argument("GUI pixel coordinate out of range");
    }
    surface.pixels[static_cast<usize>(y) * max_gui_surface_width + x] = rgba;
    return Status::success();
}

void GuiCompositor::draw_cell(Surface& surface, u32 column, u32 row, char value, u32 foreground, u32 background)
{
    const auto origin_x = column * gui_glyph_width;
    const auto origin_y = row * gui_glyph_height;
    for (u32 y = 0; y < gui_glyph_height; ++y)
    {
        const auto target_y = origin_y + y;
        if (target_y >= surface.bounds.height)
        {
            continue;
        }
        const auto row_bits = driver::BitmapFontRenderer::glyph_row(value, y);
        for (u32 x = 0; x < gui_glyph_width; ++x)
        {
            const auto target_x = origin_x + x;
            if (target_x >= surface.bounds.width)
            {
                continue;
            }
            const auto bit = x < driver::BitmapFontRenderer::glyph_width && y < driver::BitmapFontRenderer::glyph_height
                             && ((row_bits >> (driver::BitmapFontRenderer::glyph_width - 1 - x)) & 1u) != 0;
            surface.pixels[static_cast<usize>(target_y) * max_gui_surface_width + target_x] =
                bit ? foreground : background;
        }
    }
}

Status GuiCompositor::draw_text(
    SurfaceId id,
    u32 column,
    u32 row,
    std::string_view text,
    u32 foreground,
    u32 background
)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    const auto first_column = column;
    const auto columns = surface.bounds.width / gui_glyph_width;
    const auto rows = surface.bounds.height / gui_glyph_height;
    if (column >= columns || row >= rows)
    {
        return Status::success();
    }
    for (const auto value : text)
    {
        if (value == '\f')
        {
            for (auto& pixel : surface.pixels)
            {
                pixel = background;
            }
            column = first_column;
            row = 0;
            continue;
        }
        if (value == '\n')
        {
            column = first_column;
            ++row;
            if (row >= rows)
            {
                break;
            }
            continue;
        }
        if (column >= columns)
        {
            column = first_column;
            ++row;
            if (row >= rows)
            {
                break;
            }
        }
        draw_cell(surface, column, row, value, foreground, background);
        ++column;
    }
    return Status::success();
}

u32 GuiCompositor::taskbar_surface_pixel_color(const Surface& surface, u32 x, u32 y, u32 width, u32 height) const
{
    u32 color = surface.id == active_surface_id_ ? active_taskbar_button_color : taskbar_button_color;
    if (x == 0 || y == 0 || x + 1 == width || y + 1 == height)
    {
        color = surface.id == active_surface_id_ ? frame_color : inactive_title_frame_color;
    }
    else if (y == 1)
    {
        color = taskbar_edge_color;
    }
    const auto text_x = x >= 8 ? x - 8 : width;
    const auto text_y = y >= 7 ? y - 7 : height;
    const auto char_index = text_x / gui_glyph_width;
    const auto glyph_x = text_x % gui_glyph_width;
    if (char_index < surface.title.size() && glyph_x < driver::BitmapFontRenderer::glyph_width
        && text_y < driver::BitmapFontRenderer::glyph_height)
    {
        const auto row_bits = driver::BitmapFontRenderer::glyph_row(surface.title.view()[char_index], text_y);
        if (((row_bits >> (driver::BitmapFontRenderer::glyph_width - 1 - glyph_x)) & 1u) != 0)
        {
            color = theme::text;
        }
    }
    return color;
}

u32 GuiCompositor::surface_pixel_color(const Surface& surface, u32 x, u32 y) const
{
    if (surface.chrome == SurfaceChrome::plain)
    {
        return surface.pixels[static_cast<usize>(y) * max_gui_surface_width + x];
    }
    if (surface.window_state == WindowState::minimized)
    {
        return taskbar_surface_pixel_color(surface, x, y, surface.bounds.width, surface.bounds.height);
    }

    auto color = surface.pixels[static_cast<usize>(y) * max_gui_surface_width + x];
    if (x == 0 || y == 0 || x + 1 == surface.bounds.width || y + 1 == surface.bounds.height)
    {
        return surface.id == active_surface_id_ ? 0xffb7c8e4u : theme::border;
    }
    if (surface.bounds.width >= 40 && y < theme::title_height)
    {
        color = surface.id == active_surface_id_ ? theme::surface : theme::subtle;
        if (y == theme::title_height - 1)
        {
            return theme::border;
        }
        if (x >= 8 && x + 38 < surface.bounds.width && y >= 5 && text_pixel(surface.title.view(), x - 8, y - 5))
        {
            return theme::text;
        }
        const auto right = surface.bounds.width - x;
        if (y >= 3 && y <= 8)
        {
            if (right >= 8 && right <= 13)
            {
                const auto dx = right - 8;
                const auto dy = y - 3;
                if (dx == dy || dx + dy == 5)
                {
                    return theme::muted;
                }
            }
            if (right >= 17 && right <= 22 && (y == 3 || y == 8 || right == 17 || right == 22))
            {
                return theme::muted;
            }
            if (right >= 26 && right <= 31 && y == 7)
            {
                return theme::muted;
            }
        }
    }
    return color;
}

Status GuiCompositor::draw_text_at(
    SurfaceId id,
    i32 x,
    i32 y,
    std::string_view text,
    u32 foreground,
    u32 background,
    u32 width,
    u32 scale
)
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    if (scale == 0 || scale > 2)
    {
        return Status::invalid_argument("text scale must be one or two");
    }
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    auto& surface = surfaces_[index.value()];
    const auto start_x = x;
    const auto right = static_cast<i64>(x) + width;
    for (char value : text)
    {
        if (value == '\n')
        {
            x = start_x;
            y += static_cast<i32>(gui_glyph_height * scale);
            continue;
        }
        if (static_cast<i64>(x) + gui_glyph_width * scale > right)
        {
            break;
        }
        for (u32 cy = 0; cy < gui_glyph_height * scale; ++cy)
        {
            const auto py = static_cast<i64>(y) + cy;
            if (py < 0 || py >= surface.bounds.height)
            {
                continue;
            }
            const auto bits = cy / scale < driver::BitmapFontRenderer::glyph_height
                                  ? driver::BitmapFontRenderer::glyph_row(value, cy / scale)
                                  : 0;
            for (u32 cx = 0; cx < gui_glyph_width * scale; ++cx)
            {
                const auto px = static_cast<i64>(x) + cx;
                if (px < 0 || px >= surface.bounds.width)
                {
                    continue;
                }
                const bool ink = cx / scale < driver::BitmapFontRenderer::glyph_width
                                 && ((bits >> (driver::BitmapFontRenderer::glyph_width - 1 - cx / scale)) & 1u);
                surface.pixels[static_cast<usize>(py) * max_gui_surface_width + static_cast<usize>(px)] =
                    ink ? foreground : background;
            }
        }
        x += static_cast<i32>(gui_glyph_width * scale);
    }
    return Status::success();
}

Status GuiCompositor::present()
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }

    const auto mode = display_->mode();
    const bool kernel_shell = shell_mode_ == GuiShellMode::kernel_shell;
    const auto taskbar_top = kernel_shell && mode.height > taskbar_height ? mode.height - taskbar_height : mode.height;
    const bool shell_open = kernel_shell && app_window_exists(TaskbarApp::debug_shell);
    const bool files_open = kernel_shell && app_window_exists(TaskbarApp::file_manager);
    const bool tasks_open = kernel_shell && app_window_exists(TaskbarApp::task_monitor);
    const auto focused_app = active_app();
    for (u32 y = 0; y < mode.height; ++y)
    {
        for (u32 x = 0; x < mode.width; ++x)
        {
            auto color = desktop_pixel_color(mode.width, mode.height, x, y);
            if (kernel_shell)
            {
                if (const auto shell_color = taskbar_launcher_pixel_color(
                        mode.height,
                        x,
                        y,
                        TaskbarApp::debug_shell,
                        shell_open,
                        focused_app == TaskbarApp::debug_shell
                    );
                    shell_color != 0)
                {
                    color = shell_color;
                }
                if (const auto files_color = taskbar_launcher_pixel_color(
                        mode.height,
                        x,
                        y,
                        TaskbarApp::file_manager,
                        files_open,
                        focused_app == TaskbarApp::file_manager
                    );
                    files_color != 0)
                {
                    color = files_color;
                }
                if (const auto tasks_color = taskbar_launcher_pixel_color(
                        mode.height,
                        x,
                        y,
                        TaskbarApp::task_monitor,
                        tasks_open,
                        focused_app == TaskbarApp::task_monitor
                    );
                    tasks_color != 0)
                {
                    color = tasks_color;
                }
            }
            if (kernel_shell && y >= taskbar_top)
            {
                const Rect desktop{.x = 0, .y = 0, .width = mode.width, .height = mode.height};
                for (usize i = 0; i < surfaces_.size(); ++i)
                {
                    const auto& surface = surfaces_[i];
                    if (!surface.visible)
                    {
                        continue;
                    }
                    const auto bounds = minimized_bounds_for_index(i, desktop);
                    if (!point_in_gui_rect(static_cast<i32>(x), static_cast<i32>(y), bounds))
                    {
                        continue;
                    }
                    color = taskbar_surface_pixel_color(
                        surface,
                        x - static_cast<u32>(bounds.x),
                        y - static_cast<u32>(bounds.y),
                        bounds.width,
                        bounds.height
                    );
                    break;
                }
            }
            const Surface* top = nullptr;
            u32 surface_x = 0;
            u32 surface_y = 0;
            for (const auto& surface : surfaces_)
            {
                if (!surface.visible)
                {
                    continue;
                }
                if (kernel_shell && y >= taskbar_top)
                {
                    continue;
                }
                const auto local_x = static_cast<i32>(x) - surface.bounds.x;
                const auto local_y = static_cast<i32>(y) - surface.bounds.y;
                if (local_x < 0 || local_y < 0 || local_x >= static_cast<i32>(surface.bounds.width)
                    || local_y >= static_cast<i32>(surface.bounds.height))
                {
                    continue;
                }
                if (top == nullptr || surface.z_index > top->z_index)
                {
                    top = &surface;
                    surface_x = static_cast<u32>(local_x);
                    surface_y = static_cast<u32>(local_y);
                }
            }
            if (top != nullptr)
            {
                color = surface_pixel_color(*top, surface_x, surface_y);
            }
            frame_pixels_[static_cast<usize>(y) * mode.width + x] = color;
        }
    }

    if (auto status = display_->present_gui_frame(
            mode.width,
            mode.height,
            std::span<const u32>(frame_pixels_.data(), static_cast<usize>(mode.width) * mode.height)
        );
        !status.ok())
    {
        return status;
    }
    last_present_checksum_ = display_->checksum();
    return Status::success();
}

Status GuiCompositor::play_startup_animation()
{
    auto bounds = desktop_bounds();
    if (!bounds)
    {
        return bounds.status();
    }
    auto surface = create_surface(bounds.value(), "Kernel startup");
    if (!surface)
    {
        return surface.status();
    }
    const auto id = surface.value();
    static_cast<void>(set_surface_chrome(id, SurfaceChrome::plain));
    for (u32 frame = 0; frame < 12; ++frame)
    {
        static_cast<void>(fill(id, theme::canvas));
        Painter p(*this, id);
        p.text(126, 98, "ObfuscationKernel", theme::text, theme::canvas, 300, 2);
        p.text(126, 126, "Starting system services", theme::muted, theme::canvas);
        p.rect(126, 153, 222, 3, theme::border);
        p.rect(126, 153, (frame + 1) * 222 / 12, 3, theme::accent);
        if (!p.status().ok())
        {
            static_cast<void>(destroy_surface(id));
            return p.status();
        }
        if (auto status = present(); !status.ok())
        {
            static_cast<void>(destroy_surface(id));
            return status;
        }
        ++startup_animation_frames_;
    }
    return destroy_surface(id);
}

Result<SurfaceInfo> GuiCompositor::surface_info(SurfaceId id) const
{
    auto index = find_surface_index(id);
    if (!index)
    {
        return index.status();
    }
    const auto& surface = surfaces_[index.value()];
    return SurfaceInfo{
        .id = surface.id,
        .bounds = surface.bounds,
        .z_index = surface.z_index,
        .visible = surface.visible,
        .focused = surface.id == active_surface_id_,
        .window_state = surface.window_state,
        .chrome = surface.chrome,
        .app = surface.app,
        .title = surface.title.view(),
    };
}

Result<SurfaceId> GuiCompositor::taskbar_surface_at(i32 x, i32 y) const
{
    auto desktop = desktop_bounds();
    if (!desktop)
    {
        return desktop.status();
    }
    for (usize i = 0; i < surfaces_.size(); ++i)
    {
        const auto& surface = surfaces_[i];
        if (!surface.visible)
        {
            continue;
        }
        if (point_in_gui_rect(x, y, minimized_bounds_for_index(i, desktop.value())))
        {
            return surface.id;
        }
    }
    return Status::not_found("no GUI taskbar surface at point");
}

Result<SurfaceId> GuiCompositor::surface_at(i32 x, i32 y) const
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    const auto mode = display_->mode();
    const auto taskbar_top = shell_mode_ == GuiShellMode::kernel_shell && mode.height > taskbar_height
                                 ? static_cast<i32>(mode.height - taskbar_height)
                                 : static_cast<i32>(mode.height);
    if (shell_mode_ == GuiShellMode::kernel_shell && y >= taskbar_top)
    {
        return taskbar_surface_at(x, y);
    }
    const Surface* top = nullptr;
    for (const auto& surface : surfaces_)
    {
        if (!surface.visible)
        {
            continue;
        }
        const auto right = surface.bounds.x + static_cast<i32>(surface.bounds.width);
        const auto bottom = surface.bounds.y + static_cast<i32>(surface.bounds.height);
        if (x < surface.bounds.x || y < surface.bounds.y || x >= right || y >= bottom)
        {
            continue;
        }
        if (top == nullptr || surface.z_index > top->z_index)
        {
            top = &surface;
        }
    }
    if (top == nullptr)
    {
        return Status::not_found("no GUI surface at point");
    }
    return top->id;
}

Result<Rect> GuiCompositor::desktop_bounds() const
{
    if (auto status = ensure_running(); !status.ok())
    {
        return status;
    }
    const auto mode = display_->mode();
    return Rect{.x = 0, .y = 0, .width = mode.width, .height = mode.height};
}

ModuleManifest GuiModule::manifest() const
{
    static constexpr std::array exports{gui_service_id, gui_desktop_service_id};
    const auto threading = display_ != nullptr && display_->uses_cpu_gui_render_workers()
                               ? ModuleThreading::per_cpu
                               : ModuleThreading::single_threaded;
    u64 capabilities = module_capability_bit(ModuleCapability::exports_services)
                       | module_capability_bit(ModuleCapability::owns_kernel_process)
                       | module_capability_bit(ModuleCapability::handles_gui);
    if (threading == ModuleThreading::per_cpu)
    {
        capabilities |= module_capability_bit(ModuleCapability::uses_per_cpu_workers);
    }
    return ModuleManifest{
        .name = gui_module_name,
        .version = "1",
        .module_class = "gui",
        .dependencies = {},
        .exported_services = exports,
        .required_services = {},
        .built_in = true,
        .execution = ModuleExecution::kernel_process,
        .init_priority = 75,
        .threading = threading,
        .capability_mask = capabilities,
        .restart_policy = ModuleRestartPolicy::on_failure,
        .resources = ModuleResourceBudget{
            .max_threads = sched::max_threads_per_process,
            .max_services = exports.size(),
            .max_memory_pages = max_gui_surfaces * ((max_gui_surface_pixels * sizeof(u32) + 4095) / 4096),
            .max_handles = max_gui_surfaces
        },
    };
}

void* GuiModule::service(std::string_view service_id)
{
    if (service_id == gui_service_id)
    {
        return &compositor_;
    }
    if (service_id == gui_desktop_service_id)
    {
        return &desktop_;
    }
    return nullptr;
}

Status GuiModule::start(ServiceRegistry&)
{
    if (display_ == nullptr)
    {
        return Status::not_initialized("GUI module has no display binding");
    }
    if (auto status = compositor_.start(*display_); !status.ok())
    {
        return status;
    }
    return desktop_.bind(compositor_);
}

Status GuiModule::stop()
{
    if (auto status = desktop_.unbind(); !status.ok())
    {
        return status;
    }
    return compositor_.stop();
}

Status GuiModule::shutdown()
{
    return stop();
}

Status GuiSupervisor::tick()
{
    if (!module_.compositor().crashed())
    {
        return Status::success();
    }
    ++restart_attempts_;
    return modules_.restart_module(gui_module_name);
}

std::string_view gui_state_name(GuiState state)
{
    switch (state)
    {
        case GuiState::stopped:
            return "stopped";
        case GuiState::running:
            return "running";
        case GuiState::crashed:
            return "crashed";
    }
    return "unknown";
}

} // namespace ok::gui
