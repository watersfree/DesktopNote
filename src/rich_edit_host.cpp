#include "rich_edit_host.h"

#include "base64.h"
#include "win_util.h"

#include <imm.h>
#include <oleauto.h>
#include <strsafe.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace desktopnote {
namespace {

struct InputStream {
    const std::vector<std::uint8_t>* bytes = nullptr;
    std::size_t position = 0;
};

struct OutputStream {
    std::vector<std::uint8_t> bytes;
    bool failed = false;
};

DWORD CALLBACK ReadStream(DWORD_PTR cookie, LPBYTE buffer, LONG capacity, LONG* copied) {
    auto& stream = *reinterpret_cast<InputStream*>(cookie);
    const auto remaining = stream.bytes->size() - stream.position;
    const auto count = std::min<std::size_t>(remaining, static_cast<std::size_t>(capacity));
    if (count > 0) std::memcpy(buffer, stream.bytes->data() + stream.position, count);
    stream.position += count;
    *copied = static_cast<LONG>(count);
    return 0;
}

DWORD CALLBACK WriteStream(DWORD_PTR cookie, LPBYTE buffer, LONG count, LONG* copied) noexcept {
    auto& stream = *reinterpret_cast<OutputStream*>(cookie);
    try {
        stream.bytes.insert(stream.bytes.end(), buffer, buffer + count);
        *copied = count;
        return 0;
    } catch (...) {
        stream.failed = true;
        *copied = 0;
        return ERROR_OUTOFMEMORY;
    }
}

}  // namespace

RichEditHost::RichEditHost(HWND window, std::function<void()> on_change,
                           std::function<void()> on_request_render)
    : window_(window),
      on_change_(std::move(on_change)),
      on_request_render_(std::move(on_request_render)) {}

RichEditHost::~RichEditHost() {
    shutting_down_ = true;
    if (window_) {
        KillTimer(window_, kCaretTimerId);
        for (const UINT_PTR timer_id : active_timers_) {
            KillTimer(window_, timer_id);
        }
    }
    active_timers_.clear();
    if (text_services_) {
        text_services_->OnTxUIDeactivate();
        if (in_place_active_) {
            text_services_->OnTxInPlaceDeactivate();
            in_place_active_ = false;
        }
        text_services_->Release();
        text_services_ = nullptr;
    }
    if (text_unknown_) {
        if (shutdown_text_services_) {
            shutdown_text_services_(text_unknown_);
        } else {
            text_unknown_->Release();
        }
        text_unknown_ = nullptr;
    }
    if (rich_edit_module_) {
        FreeLibrary(rich_edit_module_);
        rich_edit_module_ = nullptr;
    }
}

bool RichEditHost::Initialize(const Appearance& appearance) {
    rich_edit_module_ = LoadLibraryW(L"Msftedit.dll");
    if (!rich_edit_module_) return false;

    const auto create_text_services = reinterpret_cast<PCreateTextServices>(
        GetProcAddress(rich_edit_module_, "CreateTextServices"));
    shutdown_text_services_ = reinterpret_cast<PShutdownTextServices>(
        GetProcAddress(rich_edit_module_, "ShutdownTextServices"));
    const auto iid_text_services2 = reinterpret_cast<const IID*>(
        GetProcAddress(rich_edit_module_, "IID_ITextServices2"));
    iid_text_host_ = reinterpret_cast<const IID*>(GetProcAddress(rich_edit_module_, "IID_ITextHost"));
    iid_text_host2_ = reinterpret_cast<const IID*>(GetProcAddress(rich_edit_module_, "IID_ITextHost2"));
    if (!create_text_services || !iid_text_services2 || !iid_text_host_ || !iid_text_host2_) {
        return false;
    }

    UpdateDefaultFormats(appearance);
    if (FAILED(create_text_services(nullptr, this, &text_unknown_)) || !text_unknown_) return false;
    if (FAILED(text_unknown_->QueryInterface(*iid_text_services2, reinterpret_cast<void**>(&text_services_))) ||
        !text_services_) {
        return false;
    }

    const DWORD mask = TXTBIT_RICHTEXT | TXTBIT_MULTILINE | TXTBIT_WORDWRAP |
                       TXTBIT_SAVESELECTION | TXTBIT_D2DDWRITE |
                       TXTBIT_D2DPIXELSNAPPED | TXTBIT_BACKSTYLECHANGE |
                       TXTBIT_CHARFORMATCHANGE | TXTBIT_PARAFORMATCHANGE;
    text_services_->OnTxPropertyBitsChange(mask, mask);
    text_services_->OnTxInPlaceActivate(&bounds_);
    in_place_active_ = true;
    text_services_->OnTxUIActivate();

    font_color_ = appearance.font_color;
    LRESULT ignored = 0;
    text_services_->TxSendMessage(EM_SETEVENTMASK, 0, ENM_CHANGE | ENM_SELCHANGE, &ignored);
    text_services_->TxSendMessage(EM_SETBKGNDCOLOR, FALSE, RgbToColorRef(appearance.background_color), &ignored);
    text_services_->TxSendMessage(EM_SETCHARFORMAT, SCF_DEFAULT,
                                  reinterpret_cast<LPARAM>(&character_format_), &ignored);
    text_services_->TxSendMessage(EM_SETPARAFORMAT, 0,
                                  reinterpret_cast<LPARAM>(&paragraph_format_), &ignored);
    return true;
}

void RichEditHost::SetBounds(const RECT& bounds) {
    bounds_ = bounds;
    if (text_services_ && !shutting_down_) {
        if (!in_place_active_) {
            text_services_->OnTxInPlaceActivate(&bounds_);
            in_place_active_ = true;
        }
        text_services_->OnTxPropertyBitsChange(
            TXTBIT_CLIENTRECTCHANGE | TXTBIT_EXTENTCHANGE,
            TXTBIT_CLIENTRECTCHANGE | TXTBIT_EXTENTCHANGE);
    }
}

HRESULT RichEditHost::Draw(ID2D1RenderTarget* render_target) {
    if (!text_services_ || !render_target) return E_POINTER;
    if (shutting_down_) return S_OK;
    if (bounds_.right <= bounds_.left || bounds_.bottom <= bounds_.top) return S_OK;
    const RECTL bounds{bounds_.left, bounds_.top, bounds_.right, bounds_.bottom};
    const HRESULT hr = text_services_->TxDrawD2D(render_target, &bounds, nullptr, TXTVIEW_ACTIVE);
    const bool has_focus = (GetFocus() == window_);
    if (has_focus && caret_show_ && caret_blink_on_ && !read_only_) {
        const UINT dpi = DpiForWindowOrSystem(window_);
        const float pixel_to_dip = 96.0F / static_cast<float>(dpi ? dpi : 96);
        const float x = static_cast<float>(caret_x_) * pixel_to_dip;
        const float y = static_cast<float>(caret_y_) * pixel_to_dip;
        const float w = std::max(1.8F, static_cast<float>(caret_width_) * pixel_to_dip);
        const float h = std::max(14.0F, static_cast<float>(caret_height_) * pixel_to_dip);
        ID2D1SolidColorBrush* caret_brush = nullptr;
        if (SUCCEEDED(render_target->CreateSolidColorBrush(
                D2DColor(font_color_, 0.95F), &caret_brush))) {
            render_target->FillRectangle(D2D1::RectF(x, y, x + w, y + h), caret_brush);
            caret_brush->Release();
        }
    }
    return hr;
}

bool RichEditHost::TryForwardMessage(UINT message, WPARAM wparam, LPARAM lparam, LRESULT* out_result) {
    if (out_result) *out_result = 0;
    if (!text_services_ || shutting_down_) return false;
    if (message == WM_KEYDOWN || message == WM_CHAR || message == WM_IME_CHAR ||
        message == WM_IME_COMPOSITION || message == WM_LBUTTONDOWN ||
        message == WM_RBUTTONDOWN || message == WM_SETFOCUS) {
        caret_blink_on_ = true;
    } else if (message == WM_KILLFOCUS) {
        caret_show_ = false;
        caret_blink_on_ = false;
        if (window_) KillTimer(window_, kCaretTimerId);
        RequestRender();
    }
    LRESULT result = 0;
    const HRESULT hr = text_services_->TxSendMessage(message, wparam, lparam, &result);
    if (out_result) *out_result = result;
    return hr != S_FALSE;
}

LRESULT RichEditHost::ForwardMessage(UINT message, WPARAM wparam, LPARAM lparam) {
    LRESULT result = 0;
    TryForwardMessage(message, wparam, lparam, &result);
    return result;
}

bool RichEditHost::HasTimer(UINT_PTR timer_id) const noexcept {
    return active_timers_.contains(timer_id);
}

void RichEditHost::ToggleCaretBlink() {
    if (shutting_down_) return;
    if (GetFocus() == window_ && caret_show_ && !read_only_) {
        caret_blink_on_ = !caret_blink_on_;
        RequestRender();
    }
}

bool RichEditHost::LoadRtfBase64(const std::string& content) {
    if (!text_services_) return false;
    suppress_notifications_ = true;
    LRESULT result = 0;
    if (content.empty()) {
        text_services_->TxSetText(L"");
        suppress_notifications_ = false;
        return true;
    }
    try {
        const auto bytes = DecodeBase64(content);
        InputStream input{&bytes, 0};
        EDITSTREAM stream{reinterpret_cast<DWORD_PTR>(&input), 0, ReadStream};
        text_services_->TxSendMessage(EM_STREAMIN, SF_RTF, reinterpret_cast<LPARAM>(&stream), &result);
        suppress_notifications_ = false;
        return stream.dwError == 0;
    } catch (...) {
        text_services_->TxSetText(L"");
        suppress_notifications_ = false;
        return false;
    }
}

std::optional<std::string> RichEditHost::SaveRtfBase64() {
    if (!text_services_) return std::nullopt;
    OutputStream output;
    EDITSTREAM stream{reinterpret_cast<DWORD_PTR>(&output), 0, WriteStream};
    LRESULT ignored = 0;
    const HRESULT result = text_services_->TxSendMessage(
        EM_STREAMOUT, SF_RTF, reinterpret_cast<LPARAM>(&stream), &ignored);
    if (FAILED(result) || stream.dwError != 0 || output.failed) return std::nullopt;
    try {
        return EncodeBase64(output.bytes);
    } catch (...) {
        return std::nullopt;
    }
}

std::wstring RichEditHost::PlainText() const {
    if (!text_services_) return {};
    BSTR text = nullptr;
    if (FAILED(text_services_->TxGetText(&text)) || !text) return {};
    std::wstring result(text, SysStringLen(text));
    SysFreeString(text);
    while (!result.empty() && (result.back() == L'\r' || result.back() == L'\n')) result.pop_back();
    return result;
}

void RichEditHost::ApplyCharacterFormat(CHARFORMAT2W& format) {
    if (!text_services_) return;
    LRESULT ignored = 0;
    const HRESULT result = text_services_->TxSendMessage(
        EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&format), &ignored);
    if (SUCCEEDED(result) && on_change_) on_change_();
    RequestRender(&bounds_, FALSE);
}

void RichEditHost::ApplyFontFamily(const std::wstring& family) {
    CHARFORMAT2W format{};
    format.cbSize = sizeof(format);
    format.dwMask = CFM_FACE;
    StringCchCopyW(format.szFaceName, LF_FACESIZE, family.c_str());
    ApplyCharacterFormat(format);
}

void RichEditHost::ApplyFontSize(double size_dip) {
    CHARFORMAT2W format{};
    format.cbSize = sizeof(format);
    format.dwMask = CFM_SIZE;
    format.yHeight = static_cast<LONG>(std::clamp(size_dip, 8.0, 96.0) * 15.0);
    ApplyCharacterFormat(format);
}

void RichEditHost::ApplyFontColor(std::uint32_t color) {
    font_color_ = color;
    CHARFORMAT2W format{};
    format.cbSize = sizeof(format);
    format.dwMask = CFM_COLOR;
    format.crTextColor = RgbToColorRef(color);
    ApplyCharacterFormat(format);
}

void RichEditHost::ApplyParagraphSpacing(double spacing_dip) {
    if (!text_services_) return;
    const LONG spacing_twips = static_cast<LONG>(std::clamp(spacing_dip, 0.0, 48.0) * 15.0);
    PARAFORMAT2 format{};
    format.cbSize = sizeof(format);
    format.dwMask = PFM_SPACEAFTER;
    format.dySpaceAfter = spacing_twips;
    LRESULT ignored = 0;
    CHARRANGE previous_selection{};
    text_services_->TxSendMessage(
        EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&previous_selection), &ignored);
    CHARRANGE all_text{0, -1};
    text_services_->TxSendMessage(
        EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&all_text), &ignored);
    const HRESULT result = text_services_->TxSendMessage(
        EM_SETPARAFORMAT, 0, reinterpret_cast<LPARAM>(&format), &ignored);
    text_services_->TxSendMessage(
        EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&previous_selection), &ignored);
    paragraph_format_.dwMask |= PFM_SPACEAFTER;
    paragraph_format_.dySpaceAfter = spacing_twips;
    if (SUCCEEDED(result) && on_change_) on_change_();
    RequestRender(&bounds_, FALSE);
}

void RichEditHost::SetReadOnly(bool read_only) {
    read_only_ = read_only;
    LRESULT ignored = 0;
    if (text_services_) text_services_->TxSendMessage(EM_SETREADONLY, read_only, 0, &ignored);
}

void RichEditHost::RequestRender(LPCRECT rect, BOOL erase) {
    if (shutting_down_ || !window_) return;
    if (on_request_render_) {
        on_request_render_();
    } else {
        InvalidateRect(window_, rect, erase);
    }
}

void RichEditHost::UpdateDefaultFormats(const Appearance& appearance) {
    character_format_ = {};
    character_format_.cbSize = sizeof(character_format_);
    character_format_.dwMask = CFM_FACE | CFM_SIZE | CFM_COLOR | CFM_CHARSET;
    character_format_.yHeight = static_cast<LONG>(appearance.font_size_dip * 15.0);
    character_format_.crTextColor = RgbToColorRef(appearance.font_color);
    character_format_.bCharSet = DEFAULT_CHARSET;
    character_format_.bPitchAndFamily = DEFAULT_PITCH | FF_DONTCARE;
    StringCchCopyW(character_format_.szFaceName, LF_FACESIZE, appearance.font_family.c_str());

    paragraph_format_ = {};
    paragraph_format_.cbSize = sizeof(paragraph_format_);
    paragraph_format_.dwMask = PFM_SPACEAFTER;
    paragraph_format_.dySpaceAfter = static_cast<LONG>(appearance.paragraph_spacing_dip * 15.0);
}

HRESULT RichEditHost::QueryInterface(REFIID riid, void** object) {
    if (!object) return E_POINTER;
    *object = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || (iid_text_host_ && IsEqualIID(riid, *iid_text_host_)) ||
        (iid_text_host2_ && IsEqualIID(riid, *iid_text_host2_))) {
        *object = static_cast<ITextHost2*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG RichEditHost::AddRef() { return ++references_; }
ULONG RichEditHost::Release() { return references_ > 1 ? --references_ : 1; }

HDC RichEditHost::TxGetDC() { return GetDC(window_); }
INT RichEditHost::TxReleaseDC(HDC hdc) { return ReleaseDC(window_, hdc); }
BOOL RichEditHost::TxShowScrollBar(INT, BOOL) { return TRUE; }
BOOL RichEditHost::TxEnableScrollBar(INT, INT) { return TRUE; }
BOOL RichEditHost::TxSetScrollRange(INT, LONG, INT, BOOL) { return TRUE; }
BOOL RichEditHost::TxSetScrollPos(INT, INT, BOOL) { return TRUE; }
void RichEditHost::TxInvalidateRect(LPCRECT rect, BOOL erase) {
    RequestRender(rect, erase);
}
void RichEditHost::TxViewChange(BOOL update) {
    RequestRender(&bounds_, update);
}
BOOL RichEditHost::TxCreateCaret(HBITMAP, INT width, INT height) {
    caret_width_ = std::max(width, 2);
    caret_height_ = std::max(height, 14);
    return TRUE;
}
BOOL RichEditHost::TxShowCaret(BOOL show) {
    caret_show_ = (show != FALSE);
    caret_blink_on_ = caret_show_;
    if (window_) {
        if (caret_show_ && !shutting_down_) {
            UINT blink_time = GetCaretBlinkTime();
            if (blink_time == INFINITE) {
                KillTimer(window_, kCaretTimerId);
            } else {
                if (blink_time == 0) blink_time = 530;
                SetTimer(window_, kCaretTimerId, blink_time, nullptr);
            }
        } else {
            KillTimer(window_, kCaretTimerId);
        }
    }
    RequestRender();
    return TRUE;
}
BOOL RichEditHost::TxSetCaretPos(INT x, INT y) {
    caret_x_ = x;
    caret_y_ = y;
    caret_blink_on_ = true;
    RequestRender();
    return TRUE;
}
BOOL RichEditHost::TxSetTimer(UINT id, UINT timeout) {
    if (shutting_down_ || !window_) return FALSE;
    if (SetTimer(window_, id, timeout, nullptr) == 0) return FALSE;
    active_timers_.insert(id);
    return TRUE;
}
void RichEditHost::TxKillTimer(UINT id) {
    active_timers_.erase(id);
    if (window_) KillTimer(window_, id);
}
void RichEditHost::TxScrollWindowEx(INT dx, INT dy, LPCRECT scroll, LPCRECT clip, HRGN region,
                                    LPRECT update, UINT flags) {
    ScrollWindowEx(window_, dx, dy, scroll, clip, region, update, flags);
}
void RichEditHost::TxSetCapture(BOOL capture) {
    if (capture) SetCapture(window_);
    else ReleaseCapture();
}
void RichEditHost::TxSetFocus() { SetFocus(window_); }
void RichEditHost::TxSetCursor(HCURSOR cursor, BOOL) { SetCursor(cursor); }
BOOL RichEditHost::TxScreenToClient(LPPOINT point) { return ScreenToClient(window_, point); }
BOOL RichEditHost::TxClientToScreen(LPPOINT point) { return ClientToScreen(window_, point); }
HRESULT RichEditHost::TxActivate(LONG* old_state) { if (old_state) *old_state = 0; return S_OK; }
HRESULT RichEditHost::TxDeactivate(LONG) { return S_OK; }
HRESULT RichEditHost::TxGetClientRect(LPRECT rect) { if (!rect) return E_POINTER; *rect = bounds_; return S_OK; }
HRESULT RichEditHost::TxGetViewInset(LPRECT rect) { if (!rect) return E_POINTER; SetRectEmpty(rect); return S_OK; }
HRESULT RichEditHost::TxGetCharFormat(const CHARFORMATW** format) {
    if (!format) return E_POINTER;
    *format = reinterpret_cast<const CHARFORMATW*>(&character_format_);
    return S_OK;
}
HRESULT RichEditHost::TxGetParaFormat(const PARAFORMAT** format) {
    if (!format) return E_POINTER;
    *format = reinterpret_cast<const PARAFORMAT*>(&paragraph_format_);
    return S_OK;
}
COLORREF RichEditHost::TxGetSysColor(int index) { return GetSysColor(index); }
HRESULT RichEditHost::TxGetBackStyle(TXTBACKSTYLE* style) {
    if (!style) return E_POINTER;
    *style = TXTBACK_TRANSPARENT;
    return S_OK;
}
HRESULT RichEditHost::TxGetMaxLength(DWORD* length) { if (!length) return E_POINTER; *length = 0x7FFFFFFE; return S_OK; }
HRESULT RichEditHost::TxGetScrollBars(DWORD* bars) { if (!bars) return E_POINTER; *bars = 0; return S_OK; }
HRESULT RichEditHost::TxGetPasswordChar(TCHAR* character) { if (!character) return E_POINTER; *character = 0; return S_OK; }
HRESULT RichEditHost::TxGetAcceleratorPos(LONG* position) { if (!position) return E_POINTER; *position = -1; return S_OK; }
HRESULT RichEditHost::TxGetExtent(LPSIZEL extent) {
    if (!extent) return E_POINTER;
    const UINT dpi = DpiForWindowOrSystem(window_);
    const UINT safe_dpi = dpi ? dpi : 96;
    extent->cx = MulDiv(std::max<LONG>(0, bounds_.right - bounds_.left), 2540, static_cast<int>(safe_dpi));
    extent->cy = MulDiv(std::max<LONG>(0, bounds_.bottom - bounds_.top), 2540, static_cast<int>(safe_dpi));
    return S_OK;
}
HRESULT RichEditHost::OnTxCharFormatChange(const CHARFORMATW* format) {
    if (!format) return E_INVALIDARG;
    const std::size_t copy_size = std::min<std::size_t>(format->cbSize, sizeof(character_format_));
    if (copy_size < sizeof(CHARFORMATW)) return E_INVALIDARG;
    character_format_ = {};
    std::memcpy(&character_format_, format, copy_size);
    character_format_.cbSize = static_cast<UINT>(copy_size);
    return S_OK;
}
HRESULT RichEditHost::OnTxParaFormatChange(const PARAFORMAT* format) {
    if (!format) return E_INVALIDARG;
    const std::size_t copy_size = std::min<std::size_t>(format->cbSize, sizeof(paragraph_format_));
    if (copy_size < sizeof(PARAFORMAT)) return E_INVALIDARG;
    paragraph_format_ = {};
    std::memcpy(&paragraph_format_, format, copy_size);
    paragraph_format_.cbSize = static_cast<UINT>(copy_size);
    return S_OK;
}
HRESULT RichEditHost::TxGetPropertyBits(DWORD mask, DWORD* bits) {
    if (!bits) return E_POINTER;
    DWORD value = TXTBIT_RICHTEXT | TXTBIT_MULTILINE | TXTBIT_WORDWRAP |
                  TXTBIT_SAVESELECTION | TXTBIT_D2DDWRITE |
                  TXTBIT_D2DPIXELSNAPPED;
    if (read_only_) value |= TXTBIT_READONLY;
    *bits = value & mask;
    return S_OK;
}
HRESULT RichEditHost::TxNotify(DWORD notification, void*) {
    if (!shutting_down_ && !suppress_notifications_ && notification == EN_CHANGE && on_change_) on_change_();
    return S_OK;
}
HIMC RichEditHost::TxImmGetContext() { return window_ ? ImmGetContext(window_) : nullptr; }
void RichEditHost::TxImmReleaseContext(HIMC context) {
    if (window_ && context) ImmReleaseContext(window_, context);
}
HRESULT RichEditHost::TxGetSelectionBarWidth(LONG* width) { if (!width) return E_POINTER; *width = 0; return S_OK; }

BOOL RichEditHost::TxIsDoubleClickPending() {
    MSG message{};
    return PeekMessageW(&message, window_, WM_LBUTTONDBLCLK, WM_LBUTTONDBLCLK, PM_NOREMOVE);
}
HRESULT RichEditHost::TxGetWindow(HWND* window) { if (!window) return E_POINTER; *window = window_; return S_OK; }
HRESULT RichEditHost::TxSetForegroundWindow() { return SetForegroundWindow(window_) ? S_OK : S_FALSE; }
HPALETTE RichEditHost::TxGetPalette() { return nullptr; }
HRESULT RichEditHost::TxGetEastAsianFlags(LONG* flags) { if (!flags) return E_POINTER; *flags = 0; return S_OK; }
HCURSOR RichEditHost::TxSetCursor2(HCURSOR cursor, BOOL) { return SetCursor(cursor); }
void RichEditHost::TxFreeTextServicesNotification() {}
HRESULT RichEditHost::TxGetEditStyle(DWORD, DWORD* data) { if (!data) return E_POINTER; *data = 0; return S_OK; }
HRESULT RichEditHost::TxGetWindowStyles(DWORD* style, DWORD* extended_style) {
    if (!style || !extended_style) return E_POINTER;
    *style = WS_VISIBLE | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN;
    if (read_only_) *style |= ES_READONLY;
    *extended_style = 0;
    return S_OK;
}
HRESULT RichEditHost::TxShowDropCaret(BOOL show, HDC, LPCRECT) { return TxShowCaret(show) ? S_OK : S_FALSE; }
HRESULT RichEditHost::TxDestroyCaret() {
    caret_show_ = false;
    caret_blink_on_ = false;
    if (window_) KillTimer(window_, kCaretTimerId);
    RequestRender();
    return S_OK;
}
HRESULT RichEditHost::TxGetHorzExtent(LONG* extent) { if (!extent) return E_POINTER; *extent = 0; return S_OK; }

}  // namespace desktopnote
