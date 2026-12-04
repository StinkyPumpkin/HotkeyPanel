// Hotkey Panel - in-game hotkey reference panel
// Copyright (C) 2026 StinkyPumpkin
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This program is free software: you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation, either version 3 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without
// even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
// General Public License for more details.
//
// You should have received a copy of the GNU General Public License along with this program. If
// not, see <https://www.gnu.org/licenses/>.

#include "UserIcons.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <system_error>
#include <vector>

#include <Windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace fs = std::filesystem;

namespace
{
    // --Claude 2026-11-20: a picture bigger than kSide px on a side is sent shrunk to kSide (same shape), so a
    // 2048 px picture costs the panel a sixteenth. The file itself is never changed. Windows' own picture codecs
    // (WIC) do it; SVG (drawn, any size is sharp) goes as it is.
    // --Claude 2026-12-05: 256 -> 512 (pictures that fill a whole key stay sharp at 4K), and a shrunk picture
    // without see-through parts goes as JPG (photos / generated art: many times smaller than PNG). A picture
    // already small enough is sent as it is, so a JPG the panel imported stays that JPG.
    constexpr UINT kSide = 512;
    constexpr std::uintmax_t kMaxSource = 16u * 1024 * 1024;   // a bigger file is skipped
    constexpr std::uintmax_t kMaxFile = 2u * 1024 * 1024;      // sent as it is (not shrunk): at most this big
    constexpr std::size_t kMaxFiles = 400;
    constexpr std::uintmax_t kMaxTotal = 24u * 1024 * 1024;   // all pictures together, in game
    constexpr int kMaxDepth = 3;

    std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    const char* MimeOf(const fs::path& a_path)
    {
        const std::string e = Lower(a_path.extension().string());
        if (e == ".png") return "image/png";
        if (e == ".jpg" || e == ".jpeg") return "image/jpeg";
        if (e == ".svg") return "image/svg+xml";
        if (e == ".webp") return "image/webp";
        if (e == ".gif") return "image/gif";
        return nullptr;
    }

    std::string Utf8(const fs::path& a_path)
    {
        const auto u = a_path.generic_u8string();
        return std::string(reinterpret_cast<const char*>(u.data()), u.size());
    }

    fs::path FromUtf8(const std::string& a_s)
    {
        return fs::path(std::u8string(reinterpret_cast<const char8_t*>(a_s.data()), a_s.size()));
    }

    std::string JsonStr(const std::string& a_s)
    {
        std::string q = "\"";
        for (const unsigned char c : a_s) {
            if (c == '"' || c == '\\') { q += '\\'; q += static_cast<char>(c); }
            else if (c < 0x20) { char buf[8]; std::snprintf(buf, sizeof(buf), "\\u%04x", c); q += buf; }
            else q += static_cast<char>(c);
        }
        return q + "\"";
    }

    std::string Base64(const std::string& a_in)
    {
        static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve((a_in.size() + 2) / 3 * 4);
        std::size_t i = 0;
        for (; i + 2 < a_in.size(); i += 3) {
            const unsigned n = (static_cast<unsigned char>(a_in[i]) << 16) | (static_cast<unsigned char>(a_in[i + 1]) << 8) |
                               static_cast<unsigned char>(a_in[i + 2]);
            out += k[(n >> 18) & 63]; out += k[(n >> 12) & 63]; out += k[(n >> 6) & 63]; out += k[n & 63];
        }
        if (i < a_in.size()) {
            unsigned n = static_cast<unsigned char>(a_in[i]) << 16;
            if (i + 1 < a_in.size()) n |= static_cast<unsigned char>(a_in[i + 1]) << 8;
            out += k[(n >> 18) & 63]; out += k[(n >> 12) & 63];
            out += i + 1 < a_in.size() ? k[(n >> 6) & 63] : '=';
            out += '=';
        }
        return out;
    }

    // a URL path: letters, digits and - _ . ~ / stay, everything else (spaces, UTF-8) is %XX
    std::string UrlPath(const std::string& a_rel)
    {
        static const char* hex = "0123456789ABCDEF";
        std::string out;
        for (const unsigned char c : a_rel) {
            if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') out += static_cast<char>(c);
            else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
        }
        return out;
    }

    bool ReadAll(const fs::path& a_path, std::string& a_out)
    {
        std::ifstream f(a_path, std::ios::binary);
        if (!f) return false;
        std::ostringstream ss;
        ss << f.rdbuf();
        a_out = ss.str();
        return true;
    }

    enum class Shrunk { kDone, kFits, kFailed };

    // One picture (32bpp straight BGRA, or 24bpp BGR for JPG) encoded into bytes.
    bool Encode(IWICImagingFactory* a_f, IWICBitmapSource* a_src, UINT a_w, UINT a_h, bool a_jpeg, std::string& a_out)
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<IStream> stream;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fe;
        ComPtr<IPropertyBag2> props;
        WICPixelFormatGUID pf = a_jpeg ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
        if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
            FAILED(a_f->CreateEncoder(a_jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &enc)) ||
            FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
            FAILED(enc->CreateNewFrame(&fe, &props)))
            return false;
        if (a_jpeg && props) {
            PROPBAG2 opt{};
            opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT v{};   // zeroed = what VariantInit does, without oleaut32
            v.vt = VT_R4;
            v.fltVal = 0.9f;
            props->Write(1, &opt, &v);
        }
        if (FAILED(fe->Initialize(props.Get())) || FAILED(fe->SetSize(a_w, a_h)) || FAILED(fe->SetPixelFormat(&pf)) ||
            FAILED(fe->WriteSource(a_src, nullptr)) || FAILED(fe->Commit()) || FAILED(enc->Commit()))
            return false;
        HGLOBAL mem = nullptr;
        if (FAILED(GetHGlobalFromStream(stream.Get(), &mem)) || !mem) return false;
        STATSTG st{};
        if (FAILED(stream->Stat(&st, STATFLAG_NONAME))) return false;
        const auto* p = static_cast<const char*>(GlobalLock(mem));
        if (!p) return false;
        a_out.assign(p, static_cast<std::size_t>(st.cbSize.QuadPart));
        GlobalUnlock(mem);
        return true;
    }

    // The picture at most kSide x kSide (same shape): PNG when it has see-through parts, else JPG; a_mime says which.
    // kFits = already small enough, kFailed = Windows has no codec for it (SVG, a WEBP without the codec) or the
    // file is broken.
    Shrunk ShrinkPicture(const fs::path& a_path, std::string& a_out, const char*& a_mime)
    {
        using Microsoft::WRL::ComPtr;
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        struct CoGuard { bool on; ~CoGuard() { if (on) CoUninitialize(); } } guard{ SUCCEEDED(co) };
        ComPtr<IWICImagingFactory> f;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return Shrunk::kFailed;
        ComPtr<IWICBitmapDecoder> dec;
        if (FAILED(f->CreateDecoderFromFilename(a_path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)))
            return Shrunk::kFailed;
        ComPtr<IWICBitmapFrameDecode> frame;
        UINT w = 0, h = 0;
        if (FAILED(dec->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || !w || !h) return Shrunk::kFailed;
        if (w <= kSide && h <= kSide) return Shrunk::kFits;
        const UINT nw = w >= h ? kSide : std::max<UINT>(1, static_cast<UINT>(static_cast<unsigned long long>(w) * kSide / h));
        const UINT nh = h >= w ? kSide : std::max<UINT>(1, static_cast<UINT>(static_cast<unsigned long long>(h) * kSide / w));
        ComPtr<IWICFormatConverter> conv;
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(f->CreateFormatConverter(&conv)) ||
            FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
            FAILED(f->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(conv.Get(), nw, nh, WICBitmapInterpolationModeHighQualityCubic)))
            return Shrunk::kFailed;
        ComPtr<IWICFormatConverter> straight;   // back to straight alpha
        ComPtr<IWICBitmap> bmp;                 // the shrunk pixels, kept to look at the alpha once
        if (FAILED(f->CreateFormatConverter(&straight)) ||
            FAILED(straight->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
            FAILED(f->CreateBitmapFromSource(straight.Get(), WICBitmapCacheOnLoad, &bmp)))
            return Shrunk::kFailed;
        bool seeThrough = false;
        {
            ComPtr<IWICBitmapLock> lock;
            const WICRect all{ 0, 0, static_cast<INT>(nw), static_cast<INT>(nh) };
            UINT stride = 0, size = 0;
            BYTE* px = nullptr;
            if (FAILED(bmp->Lock(&all, WICBitmapLockRead, &lock)) || FAILED(lock->GetStride(&stride)) ||
                FAILED(lock->GetDataPointer(&size, &px)) || !px)
                return Shrunk::kFailed;
            for (UINT y = 0; y < nh && !seeThrough; ++y) {
                const BYTE* row = px + static_cast<std::size_t>(y) * stride;
                for (UINT x = 0; x < nw; ++x) {
                    if (row[x * 4 + 3] != 255) { seeThrough = true; break; }
                }
            }
        }
        if (seeThrough) {
            if (!Encode(f.Get(), bmp.Get(), nw, nh, false, a_out)) return Shrunk::kFailed;
            a_mime = "image/png";
            return Shrunk::kDone;
        }
        ComPtr<IWICFormatConverter> rgb;
        if (FAILED(f->CreateFormatConverter(&rgb)) ||
            FAILED(rgb->Initialize(bmp.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
            !Encode(f.Get(), rgb.Get(), nw, nh, true, a_out))
            return Shrunk::kFailed;
        a_mime = "image/jpeg";
        return Shrunk::kDone;
    }

    struct Item
    {
        std::string rel;      // "Combat/sword.png"
        fs::path    path;
        std::uintmax_t size;
        long long   time;
    };

    // What gets sent for a picture (shrunk when big), kept until the file changes: the tablet asks for each picture
    // again on every page load, and the game rebuilds its list when anything in the folder changes.
    struct Loaded { std::uintmax_t size; long long time; std::string data; std::string mime; };
    std::mutex g_cacheMx;
    std::map<std::string, Loaded> g_cache;

    bool Load(const Item& a_item, std::string& a_data, std::string& a_mime)
    {
        {
            std::lock_guard lk(g_cacheMx);
            const auto it = g_cache.find(a_item.rel);
            if (it != g_cache.end() && it->second.size == a_item.size && it->second.time == a_item.time) {
                a_data = it->second.data;
                a_mime = it->second.mime;
                return true;
            }
        }
        const char* mime = MimeOf(a_item.path);
        if (!mime) return false;
        std::string data;
        const char* shrunkMime = nullptr;
        const Shrunk s = std::string_view(mime) == "image/svg+xml" ? Shrunk::kFailed : ShrinkPicture(a_item.path, data, shrunkMime);
        if (s == Shrunk::kDone) {
            mime = shrunkMime;
        } else {
            if (a_item.size > kMaxFile) {
                SKSE::log::warn("UserIcons: {} skipped - over 2 MB and Windows could not shrink it", a_item.rel);
                return false;
            }
            if (!ReadAll(a_item.path, data)) return false;
        }
        a_data = data;
        a_mime = mime;
        std::lock_guard lk(g_cacheMx);
        g_cache[a_item.rel] = { a_item.size, a_item.time, std::move(data), mime };
        return true;
    }

    std::vector<Item> List()
    {
        std::vector<Item> out;
        std::error_code ec;
        const fs::path dir = UserIcons::Dir();
        if (!fs::is_directory(dir, ec)) return out;
        fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            if (it.depth() >= kMaxDepth) it.disable_recursion_pending();
            std::error_code e2;
            if (!it->is_regular_file(e2) || !MimeOf(it->path())) continue;
            const auto size = it->file_size(e2);
            if (e2) continue;
            if (size == 0 || size > kMaxSource) {
                if (size > kMaxSource) SKSE::log::warn("UserIcons: {} skipped - bigger than 16 MB", Utf8(it->path().filename()));
                continue;
            }
            const auto rel = it->path().lexically_relative(dir);   // no disk lookups (MO2's VFS)
            if (rel.empty()) continue;
            const auto t = it->last_write_time(e2);
            out.push_back({ Utf8(rel), it->path(), size, e2 ? 0LL : static_cast<long long>(t.time_since_epoch().count()) });
            if (out.size() >= kMaxFiles) {
                SKSE::log::warn("UserIcons: more than {} pictures - the rest are left out", kMaxFiles);
                break;
            }
        }
        std::sort(out.begin(), out.end(), [](const Item& a, const Item& b) { return Lower(a.rel) < Lower(b.rel); });
        return out;
    }
}

fs::path UserIcons::Dir()
{
    // Skyrim runs with CWD = game root; under MO2 the VFS shows every mod's files in Data/.
    // a folder named Icons at the top of a mod, so it is easy to find
    return fs::current_path() / "Data" / "Icons";
}

std::string UserIcons::Signature()
{
    std::string sig;
    for (const auto& i : List()) sig += i.rel + '|' + std::to_string(i.size) + '|' + std::to_string(i.time) + '\n';
    return sig;
}

std::string UserIcons::BuildJson(bool a_dataUrls, int* a_count, std::size_t* a_bytes)
{
    std::string json = "[";
    int n = 0;
    std::uintmax_t total = 0;
    for (const auto& i : List()) {
        std::string url;
        if (a_dataUrls) {
            std::string data, mime;
            if (!Load(i, data, mime)) continue;
            if (total + data.size() > kMaxTotal) {
                SKSE::log::warn("UserIcons: over 24 MB of pictures - {} and the rest are left out", i.rel);
                break;
            }
            total += data.size();
            url = "data:" + mime + ";base64," + Base64(data);
        } else {
            url = "usericons/" + UrlPath(i.rel);
        }
        const auto slash = i.rel.rfind('/');
        const std::string group = slash == std::string::npos ? "Your icons" : i.rel.substr(0, slash);
        const std::string name = Utf8(FromUtf8(i.rel).stem());
        if (n++) json += ',';
        json += "{\"id\":" + JsonStr("u:" + i.rel) + ",\"name\":" + JsonStr(name) + ",\"group\":" + JsonStr(group) +
                ",\"url\":" + JsonStr(url) + "}";
    }
    json += "]";
    if (a_count) *a_count = n;
    if (a_bytes) *a_bytes = json.size();
    return json;
}

bool UserIcons::Read(const std::string& a_rel, std::string& a_data, std::string& a_mime)
{
    if (a_rel.empty() || a_rel.size() > 512 || a_rel.front() == '/' || a_rel.find('\\') != std::string::npos ||
        a_rel.find(':') != std::string::npos)
        return false;
    for (std::size_t p = 0; p <= a_rel.size();) {   // no ".." part anywhere
        const auto q = std::min(a_rel.find('/', p), a_rel.size());
        if (a_rel.compare(p, q - p, "..") == 0 || q == p) return false;
        p = q + 1;
    }
    const fs::path path = Dir() / FromUtf8(a_rel);
    std::error_code ec;
    if (!MimeOf(path) || !fs::is_regular_file(path, ec)) return false;
    const auto size = fs::file_size(path, ec);
    if (ec || size == 0 || size > kMaxSource) return false;
    const auto t = fs::last_write_time(path, ec);
    const Item item{ a_rel, path, size, ec ? 0LL : static_cast<long long>(t.time_since_epoch().count()) };
    return Load(item, a_data, a_mime);   // shrunk like the game's copy
}

namespace
{
    // A file name from what the page sent: no path or Windows-forbidden characters, at most 60 bytes (never half
    // a UTF-8 letter), no Windows device name (CON, COM1, ...); empty = "Picture".
    std::string CleanName(const std::string& a_name)
    {
        std::string out;
        for (unsigned char c : a_name) {
            if (c < 0x20 || std::string_view("\\/:*?\"<>|").find(static_cast<char>(c)) != std::string_view::npos) c = ' ';
            if (c == ' ' && (out.empty() || out.back() == ' ')) continue;
            out += static_cast<char>(c);
        }
        if (out.size() > 60) {
            std::size_t n = 60;
            while (n > 0 && (static_cast<unsigned char>(out[n]) & 0xC0) == 0x80) --n;
            out.resize(n);
        }
        while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
        while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(0, 1);
        std::string up = out;
        std::transform(up.begin(), up.end(), up.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        static const char* kDevices[] = { "CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7",
                                          "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9" };
        for (const char* d : kDevices)
            if (up == d) { out += " picture"; break; }
        return out.empty() ? std::string("Picture") : out;
    }

    std::mutex g_saveMx;   // two pictures with the same name at once still get two names
}

bool UserIcons::Save(const std::string& a_name, const std::string& a_bytes, std::string& a_rel, std::string& a_error)
{
    const auto b = [&](std::size_t i) { return static_cast<unsigned char>(a_bytes[i]); };
    const bool png = a_bytes.size() >= 8 && a_bytes.compare(0, 8, std::string("\x89PNG\r\n\x1a\n", 8)) == 0;
    const bool jpg = a_bytes.size() >= 3 && b(0) == 0xFF && b(1) == 0xD8 && b(2) == 0xFF;
    if (!png && !jpg) { a_error = "not a PNG or JPG picture"; return false; }
    if (a_bytes.size() > kMaxFile) { a_error = "bigger than 2 MB"; return false; }
    try {
        const std::string stem = CleanName(a_name);
        const char* ext = png ? ".png" : ".jpg";
        std::lock_guard lk(g_saveMx);
        std::error_code ec;
        const fs::path dir = Dir();
        fs::create_directories(dir, ec);   // under MO2 a new folder / file lands in the overwrite folder
        std::string pick;
        for (int i = 1; i < 1000 && pick.empty(); ++i) {
            const std::string s = i == 1 ? stem : stem + " (" + std::to_string(i) + ")";
            bool taken = false;
            for (const char* x : { ".png", ".jpg", ".jpeg", ".webp", ".gif", ".svg" }) {
                if (fs::exists(dir / FromUtf8(s + x), ec)) { taken = true; break; }
            }
            if (!taken) pick = s;
        }
        if (pick.empty()) { a_error = "no free name for " + stem; return false; }
        const fs::path path = dir / FromUtf8(pick + ext);
        {
            std::ofstream f(path, std::ios::binary | std::ios::trunc);
            if (!f) { a_error = "cannot write in the Icons folder"; return false; }
            f.write(a_bytes.data(), static_cast<std::streamsize>(a_bytes.size()));
            if (!f) { a_error = "writing the picture failed"; return false; }
        }
        a_rel = pick + ext;
        return true;
    } catch (const std::exception& e) {
        a_error = std::string("bad picture name (") + e.what() + ")";
        return false;
    }
}
