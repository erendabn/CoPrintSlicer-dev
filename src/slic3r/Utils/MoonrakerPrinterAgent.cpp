#include "MoonrakerPrinterAgent.hpp"
#include "PrinterIdentity.hpp"
#include "MoonrakerFilamentSources.hpp"
#include "AsioUtils.hpp"
#include "CrealityCfs.hpp"
#include "Http.hpp"
#include "IPrinterAgent.hpp"
#include "libslic3r/AppConfig.hpp"
#include "NetworkAgentFactory.hpp"
#include "bambu_networking.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/miniz_extension.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include <wx/app.h>
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "../GUI/DeviceCore/DevStorage.h"
#include "../GUI/DeviceCore/DevFirmware.h"
#include "nlohmann/json.hpp"
#include <boost/algorithm/string.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/ssl/stream_base.hpp>
#include <boost/asio/ssl/verify_mode.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/core/buffers_to_string.hpp>
#include <boost/beast/core/stream_traits.hpp>
#include <boost/beast/core/string_type.hpp>
#include <boost/beast/ssl/ssl_stream.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/beast/websocket/stream.hpp>
#include <boost/beast/websocket/stream_base.hpp>
#include <boost/beast/websocket/rfc6455.hpp>
#include <boost/beast/websocket/error.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <miniz.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/tls1.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cctype>
#include <ios>
#include <functional>
#include <exception>
#include <map>
#include <string>
#include <string_view>
#include <mutex>
#include <memory>
#include <sstream>
#include <regex>
#include <set>
#include <thread>
#include <vector>
#include <type_traits>
#include <utility>

namespace {

namespace beast     = boost::beast;
namespace http      = beast::http;
namespace websocket = beast::websocket;
namespace net       = boost::asio;
namespace ssl       = net::ssl;
using tcp           = net::ip::tcp;

struct WsEndpoint
{
    std::string host;
    std::string port;
    std::string target;
    bool        secure = false;
};

bool parse_ws_endpoint(const std::string& base_url, WsEndpoint& endpoint)
{
    if (base_url.empty()) {
        return false;
    }

    std::string url = base_url;
    if (boost::istarts_with(url, "https://")) {
        endpoint.secure = true;
        url             = url.substr(8);
    } else if (boost::istarts_with(url, "http://")) {
        url = url.substr(7);
    }

    auto slash = url.find('/');
    if (slash != std::string::npos) {
        url = url.substr(0, slash);
    }
    if (url.empty()) {
        return false;
    }

    endpoint.host = url;
    endpoint.port = endpoint.secure ? "443" : "80";
    if (auto colon = url.rfind(':'); colon != std::string::npos && url.find(']') == std::string::npos) {
        endpoint.host = url.substr(0, colon);
        endpoint.port = url.substr(colon + 1);
    }

    endpoint.target = "/websocket";
    return !endpoint.host.empty() && !endpoint.port.empty();
}

std::string map_moonraker_state(std::string state)
{
    boost::algorithm::to_lower(state);
    if (state == "printing") {
        return "RUNNING";
    }
    if (state == "paused") {
        return "PAUSE";
    }
    if (state == "complete") {
        return "FINISH";
    }
    if (state == "error" || state == "cancelled") {
        return "FAILED";
    }
    return "IDLE";
}

Slic3r::Http::ProgressFn cancel_when(std::function<bool()> cancelled)
{
    if (!cancelled) {
        return {};
    }
    return [cancelled = std::move(cancelled)](Slic3r::Http::Progress, bool& cancel) { cancel = cancelled(); };
}

uint64_t steady_now_ms()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool extract_plate_gcode(const std::string& archive_path, int plate_index, const boost::filesystem::path& gcode_path)
{
    static const std::regex plate_gcode(R"(Metadata/plate_\d+\.gcode)");

    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    if (!Slic3r::open_zip_reader(&archive, archive_path))
        return false;

    int index = mz_zip_reader_locate_file(&archive, (boost::format(GCODE_FILE_FORMAT) % plate_index).str().c_str(), nullptr, 0);
    if (index < 0) {
        int plates = 0;
        for (mz_uint i = 0, n = mz_zip_reader_get_num_files(&archive); i < n; ++i) {
            mz_zip_archive_file_stat stat;
            if (mz_zip_reader_file_stat(&archive, i, &stat) && std::regex_match(stat.m_filename, plate_gcode)) {
                index = int(i);
                ++plates;
            }
        }
        // Another plate's G-code would print the wrong part
        if (plates != 1)
            index = -1;
    }
    const bool extracted = index >= 0 && Slic3r::extract_zip_entry_to_file(&archive, mz_uint(index), gcode_path);
    Slic3r::close_zip_reader(&archive);
    return extracted;
}

// Klipper reads any uploaded file as G-code, so unless the printer prints 3MF, a .gcode.3mf bundle is uploaded as the
// plate's G-code inside it.
class UploadFile
{
public:
    UploadFile(const std::string& path, const Slic3r::PrintParams& params, bool printer_accepts_3mf) : m_source(path), m_path(path)
    {
        if (!boost::iends_with(path, ".3mf"))
            return;
        if (printer_accepts_3mf) {
            m_sends_bundle = true;
            return;
        }
        m_path.clear();
        m_failed = true;
        boost::system::error_code ec;
        const boost::filesystem::path temp_dir = boost::filesystem::temp_directory_path(ec);
        const boost::filesystem::path name     = ec ? boost::filesystem::path() :
                                                      boost::filesystem::unique_path("orca-upload-%%%%-%%%%-%%%%.gcode", ec);
        if (ec) {
            BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: no temp file to extract the plate G-code to: " << ec.message();
            return;
        }
        m_extracted = temp_dir / name;
        // plate_index is read only for a bundle, because the verify uploads leave it unset
        if (!extract_plate_gcode(path, params.plate_index, m_extracted)) {
            BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: no G-code for plate " << params.plate_index << " in " << path;
            return;
        }
        m_path   = m_extracted.string();
        m_failed = false;
    }
    ~UploadFile()
    {
        if (!m_extracted.empty()) {
            boost::system::error_code ec;
            boost::filesystem::remove(m_extracted, ec);
        }
    }
    UploadFile(const UploadFile&)            = delete;
    UploadFile& operator=(const UploadFile&) = delete;

    // ok() is false when a bundle's plate G-code could not be extracted.
    bool               ok() const { return !m_failed; }
    const std::string& path() const { return m_path; }

    std::string upload_name(std::string name) const
    {
        if (name.empty())
            name = boost::filesystem::path(m_source).filename().string();
        for (const char* extension : {".3mf", ".gcode"})
            if (boost::iends_with(name, extension))
                name.erase(name.size() - std::strlen(extension));
        // Klipper's print start can't take # ; * or control characters, newer curl uploads " as %22, and / \ would make
        // the name a path
        std::replace_if(name.begin(), name.end(), [](char c) {
            const auto byte = static_cast<unsigned char>(c);
            return byte < 0x20 || byte == 0x7F || std::string_view("\"#;*/\\").find(c) != std::string_view::npos;
        }, '_');
        // A leading dot hides the file in Fluidd and Mainsail, and a leading space may be trimmed from the stored name
        name.erase(0, name.find_first_not_of(". "));
        // Printer file systems allow 255 bytes per name
        const std::size_t max_stem = 255 - std::strlen(".gcode.3mf");
        if (name.size() > max_stem) {
            std::size_t cut = max_stem;
            while (cut > 0 && (static_cast<unsigned char>(name[cut]) & 0xC0) == 0x80)
                --cut;
            name.resize(cut);
        }
        if (name.empty())
            name = "print";
        // A bundle is named .gcode.3mf, as the print host upload names it
        return name + (m_sends_bundle ? ".gcode.3mf" : ".gcode");
    }

private:
    std::string             m_source;
    std::string             m_path;
    boost::filesystem::path m_extracted;
    bool                    m_sends_bundle = false;
    bool                    m_failed       = false;
};


std::string sanitize_klipper_gcode(const std::string& gcode)
{
    std::stringstream input(gcode);
    std::string       line;
    std::string       sanitized;
    bool              used_relative_positioning = false;

    while (std::getline(input, line)) {
        boost::trim(line);
        if (line.empty())
            continue;
        if (boost::istarts_with(line, "M1002"))
            continue;
        if (boost::istarts_with(line, "M211"))
            continue;
        if (boost::iequals(line, "G91"))
            used_relative_positioning = true;
        sanitized += line + "\n";
    }

    if (used_relative_positioning)
        sanitized += "G90\n";

    return sanitized.empty() ? gcode : sanitized;
}

std::string moonraker_light_mode_from_value(double value)
{
    return value > 0.0 ? "on" : "off";
}

std::string moonraker_light_pin_name(const std::set<std::string>& objects)
{
    static const std::vector<std::string> candidate_pins = {
        "camera_light",
        "webcam_light",
        "cam_light",
        "caselight",
        "case_light",
        "chamber_light",
        "light"
    };

    for (const std::string& pin : candidate_pins) {
        if (objects.count("output_pin " + pin) != 0 || objects.count("pwm_tool " + pin) != 0)
            return pin;
    }

    for (const std::string& object : objects) {
        if (!boost::istarts_with(object, "output_pin ") && !boost::istarts_with(object, "pwm_tool "))
            continue;
        std::string pin = object.substr(object.find(' ') + 1);
        std::string normalized = pin;
        boost::algorithm::to_lower(normalized);
        if (normalized.find("light") != std::string::npos || normalized.find("led") != std::string::npos ||
            normalized.find("camera") != std::string::npos || normalized.find("webcam") != std::string::npos)
            return pin;
    }

    return {};
}

bool json_number_value(const nlohmann::json& object, const std::vector<const char*>& keys, double& value)
{
    if (!object.is_object())
        return false;

    for (const char* key : keys) {
        if (!object.contains(key))
            continue;
        const auto& item = object[key];
        if (item.is_number()) {
            value = item.get<double>();
            return true;
        }
        if (item.is_string()) {
            try {
                value = std::stod(item.get<std::string>());
                return true;
            } catch (...) {
            }
        }
    }
    return false;
}

bool moonraker_current_z(const nlohmann::json& status_cache, double& z)
{
    if (status_cache.contains("gcode_move") && status_cache["gcode_move"].is_object()) {
        const auto& gcode_move = status_cache["gcode_move"];
        if (gcode_move.contains("gcode_position") && gcode_move["gcode_position"].is_array() &&
            gcode_move["gcode_position"].size() > 2 && gcode_move["gcode_position"][2].is_number()) {
            z = gcode_move["gcode_position"][2].get<double>();
            return true;
        }
        if (gcode_move.contains("position") && gcode_move["position"].is_array() &&
            gcode_move["position"].size() > 2 && gcode_move["position"][2].is_number()) {
            z = gcode_move["position"][2].get<double>();
            return true;
        }
    }

    if (status_cache.contains("toolhead") && status_cache["toolhead"].is_object() &&
        status_cache["toolhead"].contains("position") && status_cache["toolhead"]["position"].is_array() &&
        status_cache["toolhead"]["position"].size() > 2 && status_cache["toolhead"]["position"][2].is_number()) {
        z = status_cache["toolhead"]["position"][2].get<double>();
        return true;
    }

    return false;
}

} // namespace

namespace Slic3r {

const std::string MoonrakerPrinterAgent_VERSION = "1.0.0";

MoonrakerPrinterAgent::MoonrakerPrinterAgent(std::string log_dir) : m_cloud_agent(nullptr) { (void) log_dir; }

void MoonrakerPrinterAgent::cancel_active_http()
{
    const std::shared_ptr<ConnectLifetime> life = connect_lifetime;
    life->http_abort.store(true);
    std::lock_guard<std::mutex> lock(life->http_mutex);
    if (life->active_http != nullptr)
        life->active_http->cancel();
}

void MoonrakerPrinterAgent::publish_generation(uint64_t generation)
{
    connect_lifetime->generation.store(generation);
}

MoonrakerPrinterAgent::~MoonrakerPrinterAgent()
{
    const std::shared_ptr<ConnectLifetime> life = connect_lifetime;
    {
        std::lock_guard<std::recursive_mutex> lock(connect_mutex);
        device_info = MoonrakerDeviceInfo{};
        ++connect_generation;
        publish_generation(connect_generation.load());
    }
    life->alive.store(false);
    cancel_active_http();
    // Http progress runs about once a second even when the response is stalled,
    // so the joined connection thread sees alive=false and returns promptly.
    if (connect_thread.joinable()) {
        connect_thread.join();
    }
    stop_status_stream();
}

AgentInfo MoonrakerPrinterAgent::get_agent_info_static()
{
    return AgentInfo{MOONRAKER_PRINTER_AGENT_ID, "Moonraker", MoonrakerPrinterAgent_VERSION, "Klipper/Moonraker printer agent"};
}

void MoonrakerPrinterAgent::set_cloud_agent(std::shared_ptr<ICloudServiceAgent> cloud)
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    m_cloud_agent = cloud;
}

int MoonrakerPrinterAgent::send_message(std::string dev_id, std::string json_str, int qos, int flag)
{
    (void) qos;
    (void) flag;
    return handle_request(dev_id, json_str);
}

int MoonrakerPrinterAgent::send_message_to_printer(std::string dev_id, std::string json_str, int qos, int flag)
{
    (void) qos;
    (void) flag;
    return handle_request(dev_id, json_str);
}

int MoonrakerPrinterAgent::connect_printer(const PrinterConnectionParams& params)
{
    if (params.dev_id.empty() || params.host.empty()) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: connect_printer missing dev_id or dev_ip";
        return BAMBU_NETWORK_ERR_INVALID_HANDLE;
    }

    std::string base_url;
    std::string api_key;
    uint64_t gen;
    {
        std::lock_guard<std::recursive_mutex> lock(connect_mutex);
        init_device_info(params.dev_id, params.host, params.username, params.password, params.use_ssl, params.port);
        gen = ++connect_generation;
        publish_generation(gen);
        base_url = device_info.base_url;
        api_key  = device_info.api_key;
    }
    connect_lifetime->http_abort.store(false);

    // Stop existing status stream and clear state
    stop_status_stream();
    {
        std::lock_guard<std::recursive_mutex> lock(payload_mutex);
        status_cache = nlohmann::json::object();
    }
    has_storage.store(false);
    ws_last_emit_ms.store(0);
    ws_last_dispatch_ms.store(0);
    last_print_state.clear();

    // Launch connection in background thread (capture by value to avoid data races)
    {
        std::lock_guard<std::recursive_mutex> lock(connect_mutex);
        // Each connection thread joins the one it supersedes, so the destructor's join waits for all of them
        // Shared, so a failed thread start does not destroy the superseded thread while it is still joinable
        auto superseded = std::make_shared<std::thread>(std::move(connect_thread));
        try {
            const std::shared_ptr<ConnectLifetime> life = connect_lifetime;
            connect_thread = std::thread([this, life, dev_id = params.dev_id, base_url, api_key, gen, superseded]() {
                if (life->alive.load())
                    perform_connection_async(dev_id, base_url, api_key, gen);
                if (superseded->joinable()) {
                    superseded->join();
                }
            });
        } catch (...) {
            connect_thread = std::move(*superseded);
            throw;
        }
    }

    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::disconnect_printer()
{
    {
        std::lock_guard<std::recursive_mutex> lock(connect_mutex);
        device_info = MoonrakerDeviceInfo{};
        ++connect_generation;  // Invalidate any in-flight connection
        publish_generation(connect_generation.load());
    }
    cancel_active_http();

    stop_status_stream();
    return BAMBU_NETWORK_SUCCESS;
}

bool MoonrakerPrinterAgent::start_discovery(bool start, bool sending)
{
    (void) sending;
    if (start) {
        announce_printhost_device();
    }
    return true;
}

int MoonrakerPrinterAgent::bind_detect(std::string dev_ip, std::string sec_link, detectResult& detect)
{
    (void) sec_link;

    // The binding target is the address the user entered. device_info may still describe the
    // printer the agent was connected to before, so its identity must not be used for another
    // address. Split it the way the input dialog stores the print host and port, then derive
    // the dev_id the same way GUI_App::select_machine does.
    std::string port;
    std::string host = Http::get_host_from_url(dev_ip, &port);
    const std::string dev_id = MachineObject::dev_id_from_address(host, port);

    detect.dev_id       = dev_id;
    detect.dev_name     = dev_id;
    detect.model_id.clear();
    detect.version.clear();
    detect.connect_type = "lan";
    detect.bind_state   = "free";

    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::set_server_callback(OnServerErrFn fn)
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    on_server_err_fn = fn;
    return BAMBU_NETWORK_SUCCESS;
}

std::string MoonrakerPrinterAgent::get_user_selected_machine()
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    return selected_machine;
}

int MoonrakerPrinterAgent::set_user_selected_machine(std::string dev_id)
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    selected_machine = dev_id;
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::start_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn wait_fn)
{
    (void) wait_fn;
    return start_local_print(std::move(params), update_fn, cancel_fn);
}

int MoonrakerPrinterAgent::start_local_print_with_record(PrintParams      params,
                                                         OnUpdateStatusFn update_fn,
                                                         WasCancelledFn   cancel_fn,
                                                         OnWaitFn         wait_fn)
{
    (void) wait_fn;
    return start_local_print(std::move(params), update_fn, cancel_fn);
}

int MoonrakerPrinterAgent::start_send_gcode_to_sdcard(PrintParams      params,
                                                      OnUpdateStatusFn update_fn,
                                                      WasCancelledFn   cancel_fn,
                                                      OnWaitFn         wait_fn)
{
    (void) wait_fn;

    if (update_fn)
        update_fn(PrintingStageCreate, 0, _u8L("Preparing..."));

    UploadFile file(params.filename, params, accepts_3mf());
    if (!file.ok()) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: G-code file does not exist: " << params.filename;
        return BAMBU_NETWORK_ERR_FILE_NOT_EXIST;
    }

    std::string base_url = device_info.base_url;
    if (base_url.empty() && !params.dev_ip.empty())
        base_url = normalize_base_url(params.use_ssl_for_ftp, params.dev_ip, params.use_ssl_for_ftp ? "443" : "7125");
    std::string api_key = device_info.api_key;
    if (api_key.empty())
        api_key = params.password;

    const std::string remote_name = file.upload_name(params.project_name);
    BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: upload local=" << file.path()
                            << " remote=" << remote_name << " url=" << base_url;
    release_idle_print_file(base_url, api_key);
    if (!upload_gcode(file.path(), remote_name, base_url, api_key, update_fn, cancel_fn)) {
        return BAMBU_NETWORK_ERR_PRINT_SG_UPLOAD_FTP_FAILED;
    }

    if (update_fn)
        update_fn(PrintingStageFinished, 100, _u8L("File uploaded"));
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::start_local_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn)
{
    if (update_fn)
        update_fn(PrintingStageCreate, 0, _u8L("Preparing..."));

    // Check cancellation
    if (cancel_fn && cancel_fn()) {
        return BAMBU_NETWORK_ERR_CANCELED;
    }
    // Determine the G-code file to upload
    // params.filename may be .3mf, params.dst_file contains actual G-code
    std::string gcode_path = params.filename;
    if (!params.dst_file.empty()) {
        gcode_path = params.dst_file;
    }

    namespace fs = boost::filesystem;
    fs::path source_path(gcode_path);
    if (!fs::exists(source_path)) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: G-code file does not exist: " << gcode_path;
        return BAMBU_NETWORK_ERR_FILE_NOT_EXIST;
    }

    UploadFile file(gcode_path, params, accepts_3mf());
    if (!file.ok()) {
        return BAMBU_NETWORK_ERR_FILE_NOT_EXIST;
    }

    const std::string upload_filename = file.upload_name(params.project_name);
    std::string base_url = device_info.base_url;
    std::string api_key = device_info.api_key;
    if (api_key.empty())
        api_key = params.password;

    // Upload file
    if (update_fn)
        update_fn(PrintingStageUpload, 0, _u8L("Uploading G-code..."));
    release_idle_print_file(base_url, api_key);
    if (!upload_gcode(file.path(), upload_filename, base_url, api_key, update_fn, cancel_fn)) {
        return BAMBU_NETWORK_ERR_PRINT_LP_UPLOAD_FTP_FAILED;
    }

    // Check cancellation
    if (cancel_fn && cancel_fn()) {
        return BAMBU_NETWORK_ERR_CANCELED;
    }

    if (update_fn)
        update_fn(PrintingStageSending, 0, _u8L("Starting print..."));
    if (!print_uploaded_file(params, upload_filename)) {
        return BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;
    }

    if (update_fn)
        update_fn(PrintingStageFinished, 100, _u8L("Print started"));
    return BAMBU_NETWORK_SUCCESS;
}

bool MoonrakerPrinterAgent::print_uploaded_file(const PrintParams& /*params*/, const std::string& filename)
{
    // Start print via gcode script (simpler than JSON-RPC); quoted so spaces and apostrophes stay part of the name
    return send_gcode_sync(device_info.dev_id, "SDCARD_PRINT_FILE FILENAME=\"" + filename + "\"");
}

bool MoonrakerPrinterAgent::accepts_3mf() const
{
    const PresetBundle*     bundle  = GUI::wxGetApp().preset_bundle;
    const ConfigOptionBool* use_3mf = bundle ? bundle->printers.get_edited_preset().config.option<ConfigOptionBool>("use_3mf") : nullptr;
    return use_3mf != nullptr && use_3mf->value;
}

int MoonrakerPrinterAgent::start_sdcard_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn)
{
    if (update_fn)
        update_fn(PrintingStageCreate, 0, "Preparing...");

    if (cancel_fn && cancel_fn()) {
        return BAMBU_NETWORK_ERR_CANCELED;
    }

    std::string remote = params.dst_file.empty() ? params.filename : params.dst_file;
    if (remote.empty()) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: start_sdcard_print missing filename";
        return BAMBU_NETWORK_ERR_FILE_NOT_EXIST;
    }
    if (remote.front() == '/')
        remote.erase(remote.begin());

    if (update_fn)
        update_fn(PrintingStageSending, 0, "Starting print...");
    if (!start_printer_print(remote)) {
        return BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;
    }

    if (update_fn)
        update_fn(PrintingStageFinished, 100, "Print started");
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::set_on_ssdp_msg_fn(OnMsgArrivedFn fn)
{
    {
        std::lock_guard<std::recursive_mutex> lock(state_mutex);
        on_ssdp_msg_fn = fn;
    }
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::set_on_printer_connected_fn(OnPrinterConnectedFn fn)
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    on_printer_connected_fn = fn;
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::set_on_subscribe_failure_fn(GetSubscribeFailureFn fn)
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    on_subscribe_failure_fn = fn;
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::set_on_message_fn(OnMessageFn fn)
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    on_message_fn = fn;
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::set_on_user_message_fn(OnMessageFn fn)
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    on_user_message_fn = fn;
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::set_on_local_connect_fn(OnLocalConnectedFn fn)
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    on_local_connect_fn = fn;
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::set_on_local_message_fn(OnMessageFn fn)
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    on_local_message_fn = fn;
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::set_queue_on_main_fn(QueueOnMainFn fn)
{
    std::lock_guard<std::recursive_mutex> lock(state_mutex);
    queue_on_main_fn = fn;
    return BAMBU_NETWORK_SUCCESS;
}

void MoonrakerPrinterAgent::build_ams_payload(int ams_count, int max_lane_index, const std::vector<AmsTrayData>& trays)
{

    // Look up MachineObject via DeviceManager
    auto* dev_manager = GUI::wxGetApp().getDeviceManager();
    if (!dev_manager) {
        return;
    }
    MachineObject* obj = dev_manager->get_my_machine(device_info.dev_id);
    if (!obj) {
        return;
    }

    // Build BBL-format JSON for DevFilaSystemParser::ParseV1_0
    nlohmann::json ams_json = nlohmann::json::object();
    nlohmann::json ams_array = nlohmann::json::array();

    // Calculate ams_exist_bits and tray_exist_bits
    unsigned long ams_exist_bits = 0;
    unsigned long tray_exist_bits = 0;

    for (int ams_id = 0; ams_id < ams_count; ++ams_id) {
        ams_exist_bits |= (1 << ams_id);

        nlohmann::json ams_unit = nlohmann::json::object();
        ams_unit["id"] = std::to_string(ams_id);
        ams_unit["info"] = "0002";  // treat as AMS_LITE 
        if (const std::string name = ams_unit_name(ams_id); !name.empty()) {
            ams_unit["display_name"] = name;
        }

        nlohmann::json tray_array = nlohmann::json::array();
        int max_slot_in_this_ams = std::min(3, max_lane_index - ams_id * 4);
        for (int slot_id = 0; slot_id <= max_slot_in_this_ams; ++slot_id) {
            int slot_index = ams_id * 4 + slot_id;

            // Find tray with matching slot_index
            const AmsTrayData* tray = nullptr;
            for (const auto& t : trays) {
                if (t.slot_index == slot_index) {
                    tray = &t;
                    break;
                }
            }

            nlohmann::json tray_json = nlohmann::json::object();
            tray_json["id"] = std::to_string(slot_id);
            tray_json["tag_uid"] = "0000000000000000";

            if (tray && tray->has_filament) {
                tray_exist_bits |= (1 << slot_index);

                tray_json["tray_info_idx"] = tray->tray_info_idx;
                tray_json["tray_type"] = tray->tray_type;
                tray_json["tray_color"] = normalize_color_value(tray->tray_color);
                // "ctype" uses the filament_colour_type values (0 = gradient, 1 = solid or segments).
                const bool     multi = tray->tray_colors.size() > 1;
                nlohmann::json cols  = nlohmann::json::array();
                if (multi) {
                    for (const std::string& color : tray->tray_colors)
                        cols.push_back(normalize_color_value(color));
                } else {
                    cols.push_back(tray_json["tray_color"]);
                }
                tray_json["cols"]  = cols;
                tray_json["ctype"] = multi && tray->colors_gradient ? 0 : 1;

                // Add temperature data if provided
                if (tray->bed_temp > 0) {
                    tray_json["bed_temp"] = std::to_string(tray->bed_temp);
                }
                if (tray->nozzle_temp > 0) {
                    tray_json["nozzle_temp_max"] = std::to_string(tray->nozzle_temp);
                }
            } else {
                tray_json["tray_info_idx"] = "";
                tray_json["tray_type"] = "";
                tray_json["tray_color"] = "00000000";
                tray_json["tray_slot_placeholder"] = "1";
            }

            tray_array.push_back(tray_json);
        }
        ams_unit["tray"] = tray_array;
        ams_array.push_back(ams_unit);
    }

    // Format as hex strings (matching BBL protocol)
    std::ostringstream ams_exist_ss;
    ams_exist_ss << std::hex << std::uppercase << ams_exist_bits;
    std::ostringstream tray_exist_ss;
    tray_exist_ss << std::hex << std::uppercase << tray_exist_bits;

    ams_json["ams"] = ams_array;
    ams_json["ams_exist_bits"] = ams_exist_ss.str();
    ams_json["tray_exist_bits"] = tray_exist_ss.str();

    // Wrap in the expected structure for ParseV1_0
    nlohmann::json print_json = nlohmann::json::object();
    print_json["ams"] = ams_json;

    // Call the parser to populate DevFilaSystem
    DevFilaSystemParser::ParseV1_0(print_json, obj, obj->GetFilaSystem().get(), false);
    BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent::build_ams_payload: Parsed " << trays.size() << " trays";

    // Set printer_type so update_sync_status() can match it against the preset's printer type.
    // Without this, the comparison fails and all sync badges are cleared.
    if (device_info.identity_confirmed &&
        (device_info.model_id == "Co_Print_Quadro" || device_info.model_id == "Co_Print_ChromaSet") &&
        registered_printer_type_changed(obj->printer_type,
            device_info.model_id == "Co_Print_Quadro" ? PrinterIdentityKind::Quadro : PrinterIdentityKind::ChromaSet))
        obj->printer_type = device_info.model_id;

    // Set push counters so is_info_ready() returns true for pull-mode agents.
    if (obj->m_push_count == 0) {
        obj->m_push_count = 1;
    }
    if (obj->m_full_msg_count == 0) {
        obj->m_full_msg_count = 1;
    }
    obj->last_push_time = std::chrono::system_clock::now();

    // SelectMachineDialog blocks printing with "No SD card" unless the storage state is normal.
    obj->GetStorage()->set_sdcard_state(has_storage.load() ? DevStorage::HAS_SDCARD_NORMAL : DevStorage::NO_SDCARD);

    // Populate module_vers so is_info_ready() passes the version check.
    // Moonraker printers don't have BBL-style version info, but we need a non-empty map.
    if (obj->module_vers.empty()) {
        DevFirmwareVersionInfo ota_info;
        ota_info.name = "ota";
        ota_info.sw_ver = "1.0.0";  // Placeholder version for Moonraker printers
        obj->module_vers.emplace("ota", ota_info);
    }
}

bool MoonrakerPrinterAgent::fetch_filament_info(std::string dev_id, FilamentSyncMode /*sync_mode*/)
{
    std::vector<AmsTrayData> trays;
    int max_lane_index = 0;
    const auto source = select_moonraker_filament_data(trays, max_lane_index,
        [this](auto& out, int& index) { return fetch_moonraker_filament_data(out, index); },
        [this](auto& out, int& index) { return fetch_hh_filament_info(out, index); },
        [this](auto& out, int& index) { return fetch_creality_cfs_data(out, index); });

    switch (source) {
    case MoonrakerFilamentSource::Lanes:
        BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent::fetch_filament_info: Detected Moonraker filament system with "
                                << (max_lane_index + 1) << " lanes";
        break;
    case MoonrakerFilamentSource::HappyHare:
        BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent::fetch_filament_info: Detected Happy Hare MMU with "
                                << trays.size() << " loaded gates and " << (max_lane_index + 1) << " slots";
        break;
    case MoonrakerFilamentSource::CrealityCfs:
        BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent::fetch_filament_info: Detected Creality CFS with "
                                << (max_lane_index + 1) << " slots";
        break;
    case MoonrakerFilamentSource::EmptyLanes:
        BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent::fetch_filament_info: Preserving empty lane_data topology with "
                                << (max_lane_index + 1) << " lanes";
        break;
    case MoonrakerFilamentSource::None:
        BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent::fetch_filament_info: No MMU system detected";
        return false;
    }

    build_ams_payload((max_lane_index + 4) / 4, max_lane_index, trays);
    return true;
}

std::string MoonrakerPrinterAgent::trim_and_upper(const std::string& input)
{
    std::string result = input;
    boost::trim(result);
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return result;
}

std::string MoonrakerPrinterAgent::map_filament_type_to_generic_id(const std::string& filament_type)
{
    const std::string upper = trim_and_upper(filament_type);

    // Normalize reported material names (trimmed, uppercased) to an OrcaFilamentLibrary
    // generic family. The family's filament_id is resolved from the loaded system presets
    // below rather than hardcoded, so profile id re-mints never require touching this table.
    // scripts/test_moonraker_lane_data.py parses this initializer; keep the {"A", "B"} format.
    static const std::map<std::string, std::string> type_to_ofl_family = {
        // PLA variants
        {"PLA", "PLA"},
        {"PLA+", "PLA"},
        {"PLA PRO", "PLA"},
        {"PLA-CF", "PLA-CF"},
        {"PLA MATTE", "PLA Matte"},
        {"PLA-MATTE", "PLA Matte"},
        {"PLA SILK", "PLA Silk"},
        {"PLA-SILK", "PLA Silk"},
        {"PLA HIGH SPEED", "PLA High Speed"},
        {"PLA-HS", "PLA High Speed"},
        {"PLA HS", "PLA High Speed"},

        // ABS/ASA variants
        {"ABS", "ABS"},
        {"ABS+", "ABS"},
        {"ASA", "ASA"},

        // PETG/PET variants
        {"PETG", "PETG"},
        {"PETG+", "PETG"},
        {"PET", "PETG"},
        {"PETG HF", "PETG HF"},
        {"PETG-HF", "PETG HF"},
        {"PETG-CF", "PETG-CF"},
        {"PCTG", "PCTG"},

        // PA/Nylon variants
        {"PA", "PA"},
        {"NYLON", "PA"},
        {"PA-CF", "PA-CF"},
        {"PPA", "PPA-CF"},
        {"PPA-CF", "PPA-CF"},
        {"PPA-GF", "PPA-GF"},

        // PC variants
        {"PC", "PC"},

        // PP/PE variants
        {"PE", "PE"},
        {"PE-CF", "PE-CF"},
        {"PP", "PP"},
        {"PP-CF", "PP-CF"},
        {"PP-GF", "PP-GF"},

        // Support materials
        {"PVA", "PVA"},
        {"HIPS", "HIPS"},
        {"BVOH", "BVOH"},

        // TPU variants
        {"TPU", "TPU"},

        // Other materials
        {"EVA", "EVA"},
        {"PHA", "PHA"},
        {"COPE", "CoPE"},
        {"SBS", "SBS"},
    };

    auto it = type_to_ofl_family.find(upper);
    if (it == type_to_ofl_family.end())
        return UNKNOWN_FILAMENT_ID;

    if (auto* bundle = GUI::wxGetApp().preset_bundle) {
        const Preset* preset = bundle->filaments.find_preset("Generic " + it->second + " @System");
        if (preset != nullptr && preset->is_system && !preset->filament_id.empty())
            return preset->filament_id;
    }

    // Unknown material, or no loaded preset data to resolve against
    return UNKNOWN_FILAMENT_ID;
}

bool MoonrakerPrinterAgent::fetch_creality_cfs_data(std::vector<AmsTrayData>& trays, int& max_lane_index)
{
    const std::string url = join_url(device_info.base_url, "/printer/objects/query?box");
    std::string response_body;
    auto http = Http::get(url);
    if (!device_info.api_key.empty())
        http.header("X-Api-Key", device_info.api_key);
    http.timeout_connect(5).timeout_max(10)
        .on_complete([&](std::string body, unsigned status) {
            if (status == 200)
                response_body = std::move(body);
        })
        .perform_sync();

    std::vector<CrealityCfsSlot> slots;
    if (response_body.empty() || !parse_creality_cfs_response(response_body, slots) || slots.empty())
        return false;

    trays.clear();
    max_lane_index = 0;
    auto* bundle = GUI::wxGetApp().preset_bundle;
    for (const auto& slot : slots) {
        AmsTrayData data;
        data.slot_index = slot.slot_index;
        data.tray_type = slot.material_type;
        data.tray_color = slot.color;
        data.has_filament = true;
        data.tray_info_idx = bundle ? bundle->filaments.filament_id_by_type(data.tray_type) : std::string();
        if (data.tray_info_idx.empty())
            data.tray_info_idx = map_filament_type_to_generic_id(data.tray_type);
        max_lane_index = std::max(max_lane_index, data.slot_index);
        trays.push_back(std::move(data));
    }
    BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent::fetch_creality_cfs_data: Detected " << trays.size() << " CFS slots";
    return true;
}

// JSON helper methods - null-safe accessors
std::string MoonrakerPrinterAgent::safe_json_string(const nlohmann::json& obj, const char* key)
{
    auto it = obj.find(key);
    if (it != obj.end() && it->is_string())
        return it->get<std::string>();
    return "";
}

int MoonrakerPrinterAgent::safe_json_int(const nlohmann::json& obj, const char* key)
{
    auto it = obj.find(key);
    if (it != obj.end() && it->is_number())
        return it->get<int>();
    return 0;
}

std::string MoonrakerPrinterAgent::safe_array_string(const nlohmann::json& arr, int idx)
{
    if (arr.is_array() && idx >= 0 && idx < static_cast<int>(arr.size()) && arr[idx].is_string())
        return arr[idx].get<std::string>();
    return "";
}

int MoonrakerPrinterAgent::safe_array_int(const nlohmann::json& arr, int idx)
{
    if (arr.is_array() && idx >= 0 && idx < static_cast<int>(arr.size()) && arr[idx].is_number())
        return arr[idx].get<int>();
    return 0;
}

std::string MoonrakerPrinterAgent::normalize_color_value(const std::string& color)
{
    std::string value = color;
    boost::trim(value);

    // Remove 0x or 0X prefix if present
    if (value.size() >= 2 && (value.rfind("0x", 0) == 0 || value.rfind("0X", 0) == 0)) {
        value = value.substr(2);
    }
    // Remove # prefix if present
    if (!value.empty() && value[0] == '#') {
        value = value.substr(1);
    }

    // Extract only hex digits
    std::string normalized;
    for (char c : value) {
        if (std::isxdigit(static_cast<unsigned char>(c))) {
            normalized.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
    }

    // If 6 hex digits, add FF alpha
    if (normalized.size() == 6) {
        normalized += "FF";
    }

    // Validate length - return default if invalid
    if (normalized.size() != 8) {
        return "00000000";
    }

    return normalized;
}

// Fetch filament info from moonraker database
bool MoonrakerPrinterAgent::fetch_moonraker_filament_data(std::vector<AmsTrayData>& trays, int& max_lane_index)
{
    // Fetch lane data from Moonraker database
    std::string url = join_url(device_info.base_url, "/server/database/item?namespace=lane_data");

    std::string response_body;
    bool success = false;
    std::string http_error;

    auto http = Http::get(url);
    if (!device_info.api_key.empty()) {
        http.header("X-Api-Key", device_info.api_key);
    }
    http.timeout_connect(5)
        .timeout_max(10)
        .on_complete([&](std::string body, unsigned status) {
            if (status == 200) {
                response_body = body;
                success = true;
            } else {
                http_error = "HTTP error: " + std::to_string(status);
            }
        })
        .on_error([&](std::string body, std::string err, unsigned status) {
            http_error = err;
            if (status > 0) {
                http_error += " (HTTP " + std::to_string(status) + ")";
            }
        })
        .perform_sync();

    if (!success) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent::fetch_moonraker_filament_data: Failed to fetch lane data: " << http_error;
        return false;
    }

    auto json = nlohmann::json::parse(response_body, nullptr, false, true);
    if (json.is_discarded()) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent::fetch_moonraker_filament_data: Invalid JSON response";
        return false;
    }

    // Expected structure: { "result": { "namespace": "lane_data", "value": { "lane1": {...}, ... } } }
    if (!json.contains("result") || !json["result"].contains("value") || !json["result"]["value"].is_object()) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent::fetch_moonraker_filament_data: Unexpected JSON structure or no lane_data found";
        return false;
    }

    // Parse response into AmsTrayData
    const auto& value = json["result"]["value"];
    trays.clear();
    max_lane_index = 0;

    for (const auto& [lane_key, lane_obj] : value.items()) {
        if (!lane_obj.is_object()) {
            continue;
        }

        // Extract lane index from the "lane" field (tool number, 0-based)
        std::string lane_str = safe_json_string(lane_obj, "lane");
        int lane_index = -1;
        if (!lane_str.empty()) {
            try {
                lane_index = std::stoi(lane_str);
            } catch (...) {
                lane_index = -1;
            }
        }

        if (lane_index < 0) {
            continue;
        }

        AmsTrayData tray;
        tray.slot_index = lane_index;
        tray.tray_color = safe_json_string(lane_obj, "color");
        tray.tray_type = safe_json_string(lane_obj, "material");
        tray.bed_temp = safe_json_int(lane_obj, "bed_temp");
        tray.nozzle_temp = safe_json_int(lane_obj, "nozzle_temp");
        tray.has_filament = !tray.tray_type.empty();
        // A lane's filament_id goes to AMS sync as the tray id, which matches it like a Bambu tray's
        // and falls back to the material type when no compatible preset carries it. Only a string
        // counts: Happy Hare writes Spoolman's numeric filament record id under the same key.
        tray.tray_info_idx = safe_json_string(lane_obj, "filament_id");
        auto* bundle = GUI::wxGetApp().preset_bundle;
        if (tray.tray_info_idx.empty() && bundle)
            tray.tray_info_idx = bundle->filaments.filament_id_by_type(tray.tray_type);
        if (tray.tray_info_idx.empty())
            tray.tray_info_idx = map_filament_type_to_generic_id(tray.tray_type);

        max_lane_index = std::max(max_lane_index, lane_index);
        trays.push_back(tray);
    }

    if (trays.empty()) {
        BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent::fetch_moonraker_filament_data: No lanes found";
        return false;
    }

    return true;
}

// Fetch filament info from Happy Hare MMU
bool MoonrakerPrinterAgent::fetch_hh_filament_info(std::vector<AmsTrayData>& trays, int& max_lane_index)
{
    // Query Happy Hare MMU status
    std::string url = join_url(device_info.base_url, "/printer/objects/query?mmu");

    std::string response_body;
    bool success = false;
    std::string http_error;

    auto http = Http::get(url);
    if (!device_info.api_key.empty()) {
        http.header("X-Api-Key", device_info.api_key);
    }
    http.timeout_connect(5)
        .timeout_max(10)
        .on_complete([&](std::string body, unsigned status) {
            if (status == 200) {
                response_body = body;
                success = true;
            } else {
                http_error = "HTTP error: " + std::to_string(status);
            }
        })
        .on_error([&](std::string body, std::string err, unsigned status) {
            http_error = err;
            if (status > 0) {
                http_error += " (HTTP " + std::to_string(status) + ")";
            }
        })
        .perform_sync();

    if (!success) {
        BOOST_LOG_TRIVIAL(debug) << "MoonrakerPrinterAgent::fetch_hh_filament_info: Failed to fetch HH data: " << http_error;
        return false;
    }

    auto json = nlohmann::json::parse(response_body, nullptr, false, true);
    if (json.is_discarded()) {
        BOOST_LOG_TRIVIAL(debug) << "MoonrakerPrinterAgent::fetch_hh_filament_info: Invalid JSON response";
        return false;
    }

    // Expected structure: { "result": { "status": { "mmu": { ... } } } }
    if (!json.contains("result") || !json["result"].contains("status") ||
        !json["result"]["status"].contains("mmu") || !json["result"]["status"]["mmu"].is_object()) {
        BOOST_LOG_TRIVIAL(debug) << "MoonrakerPrinterAgent::fetch_hh_filament_info: No mmu object in response";
        return false;
    }

    const auto& mmu = json["result"]["status"]["mmu"];

    // Check if HH is installed (empty mmu object means HH not installed)
    if (mmu.empty()) {
        BOOST_LOG_TRIVIAL(debug) << "MoonrakerPrinterAgent::fetch_hh_filament_info: Empty mmu object (HH not installed)";
        return false;
    }

    // Get num_gates
    if (!mmu.contains("num_gates") || !mmu["num_gates"].is_number()) {
        BOOST_LOG_TRIVIAL(debug) << "MoonrakerPrinterAgent::fetch_hh_filament_info: No num_gates field";
        return false;
    }

    int num_gates = mmu["num_gates"].get<int>();
    if (num_gates <= 0) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent::fetch_hh_filament_info: Invalid num_gates: " << num_gates;
        return false;
    }

    // Get arrays
    const auto& gate_status = mmu.contains("gate_status") ? mmu["gate_status"] : nlohmann::json::array();
    const auto& gate_material = mmu.contains("gate_material") ? mmu["gate_material"] : nlohmann::json::array();
    const auto& gate_color = mmu.contains("gate_color") ? mmu["gate_color"] : nlohmann::json::array();
    const auto& gate_temperature = mmu.contains("gate_temperature") ? mmu["gate_temperature"] : nlohmann::json::array();

    if (!gate_status.is_array() || !gate_material.is_array() ||
        !gate_color.is_array() || !gate_temperature.is_array()) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent::fetch_hh_filament_info: HH arrays not found or invalid type";
        return false;
    }

    // Parse gate data
    trays.clear();
    max_lane_index = 0;

    for (int gate_idx = 0; gate_idx < num_gates; ++gate_idx) {
        // Check gate_status: -1 = unknown, 0 = empty, 1 or 2 = available
        int status = safe_array_int(gate_status, gate_idx);
        if (status <= 0) {
            continue;  // Skip unknown or empty gates
        }

        // Extract gate data
        std::string material = safe_array_string(gate_material, gate_idx);
        std::string color = safe_array_string(gate_color, gate_idx);
        int nozzle_temp = safe_array_int(gate_temperature, gate_idx);

        // Skip if no material type (empty gate)
        if (material.empty()) {
            continue;
        }

        AmsTrayData tray;
        tray.slot_index = gate_idx;
        tray.tray_type = material;
        tray.tray_color = color;
        tray.nozzle_temp = nozzle_temp;
        tray.bed_temp = 0;  // HH doesn't provide bed temp in gate arrays
        tray.has_filament = true;

        auto* bundle = GUI::wxGetApp().preset_bundle;
        tray.tray_info_idx = bundle ? bundle->filaments.filament_id_by_type(tray.tray_type) : std::string();
        if (tray.tray_info_idx.empty())
            tray.tray_info_idx = map_filament_type_to_generic_id(tray.tray_type);

        max_lane_index = std::max(max_lane_index, gate_idx);
        trays.push_back(tray);
    }

    if (trays.empty()) {
        BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent::fetch_hh_filament_info: No valid HH gates found";
        return false;
    }

    return true;
}

int MoonrakerPrinterAgent::handle_request(const std::string& dev_id, const std::string& json_str)
{
    auto json = nlohmann::json::parse(json_str, nullptr, false);
    if (json.is_discarded()) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: Invalid JSON request";
        return BAMBU_NETWORK_ERR_INVALID_RESULT;
    }

    // Handle info commands
    if (json.contains("info") && json["info"].contains("command")) {
        const auto& command = json["info"]["command"];
        if (command.is_string() && command.get<std::string>() == "get_version") {
            return send_version_info(dev_id);
        }
    }

    // Handle system commands
    if (json.contains("system") && json["system"].contains("command")) {
        const auto& command = json["system"]["command"];
        if (command.is_string() && command.get<std::string>() == "get_access_code") {
            return send_access_code(dev_id);
        }
        if (command.is_string() && command.get<std::string>() == "ledctrl") {
            const auto& system = json["system"];
            const std::string led_node = system.value("led_node", "");
            if (!led_node.empty() && led_node != "chamber_light" && led_node != "chamber_light2")
                return BAMBU_NETWORK_SUCCESS;

            const std::string led_mode = system.value("led_mode", "off");
            const bool        light_on = boost::iequals(led_mode, "on") || boost::iequals(led_mode, "flashing");
            const double      value    = light_on ? 1.0 : 0.0;

            std::string light_pin;
            {
                std::lock_guard<std::recursive_mutex> lock(payload_mutex);
                light_pin = moonraker_light_pin_name(available_objects);
            }

            bool sent = false;
            if (!light_pin.empty()) {
                sent = send_gcode_sync(dev_id, "SET_PIN PIN=" + light_pin + " VALUE=" + std::to_string(value));
            } else {
                sent = send_gcode_sync(dev_id, light_on ? "M355 S1" : "M355 S0");
            }

            if (sent) {
                nlohmann::json updates;
                updates["__chamber_light"]["mode"] = moonraker_light_mode_from_value(value);
                if (!light_pin.empty())
                    updates["output_pin " + light_pin]["value"] = value;
                update_status_cache(updates);

                nlohmann::json message;
                {
                    std::lock_guard<std::recursive_mutex> lock(payload_mutex);
                    message = build_print_payload_locked();
                }
                dispatch_message(dev_id, message.dump());
                return BAMBU_NETWORK_SUCCESS;
            }

            return BAMBU_NETWORK_ERR_SEND_MSG_FAILED;
        }
    }

    if (json.contains("pushing") && json["pushing"].contains("command")) {
        const auto& command = json["pushing"]["command"];
        if (command.is_string() && command.get<std::string>() == "pushall") {
            nlohmann::json status;
            std::string    error;
            if (!query_printer_status(device_info.base_url, device_info.api_key, status, error, {})) {
                BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: pushall status query failed: " << error;
                return BAMBU_NETWORK_ERR_CONNECTION_TO_PRINTER_FAILED;
            }
            update_status_cache(status);
            nlohmann::json payload;
            {
                std::lock_guard<std::recursive_mutex> lock(payload_mutex);
                payload = build_print_payload_locked();
            }
            dispatch_message(dev_id, payload.dump());
            return BAMBU_NETWORK_SUCCESS;
        }
    }

    // Handle print commands
    if (json.contains("print") && json["print"].contains("command")) {
        const auto& command = json["print"]["command"];
        if (!command.is_string()) {
            BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: print command is not a string";
            return BAMBU_NETWORK_ERR_INVALID_RESULT;
        }

        const std::string cmd = command.get<std::string>();

        // Handle gcode_line command - this is how G-code commands are sent from CoPrintSlicer
        if (cmd == "gcode_line") {
            if (!json["print"].contains("param") || !json["print"]["param"].is_string()) {
                BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: gcode_line missing param value, full json: " << json_str;
                return BAMBU_NETWORK_ERR_INVALID_RESULT;
            }
            std::string gcode = json["print"]["param"].get<std::string>();

            // Extract sequence_id from request if present
            std::string sequence_id;
            if (json["print"].contains("sequence_id") && json["print"]["sequence_id"].is_string()) {
                sequence_id = json["print"]["sequence_id"].get<std::string>();
            }

            nlohmann::json response;
            response["print"]["command"] = "gcode_line";
            if (!sequence_id.empty()) {
                response["print"]["sequence_id"] = sequence_id;
            }
            response["print"]["param"] = gcode;

            send_gcode_async(dev_id, gcode, [this, dev_id, response](bool success) mutable {
                response["print"]["result"] = success ? "success" : "failed";
                dispatch_message(dev_id, response.dump());
            });
            return BAMBU_NETWORK_SUCCESS;
        }

        // Print control commands
        if (cmd == "pause") {
            return pause_print(dev_id);
        }
        if (cmd == "resume") {
            return resume_print(dev_id);
        }
        if (cmd == "stop") {
            return cancel_print(dev_id);
        }

        // Bed temperature - UI sends "temp" field
        if (cmd == "set_bed_temp") {
            int temp = -1;
            if (json["print"].contains("temp")) {
                const auto& tnode = json["print"]["temp"];
                if (tnode.is_number()) {
                    temp = tnode.get<int>();
                } else if (tnode.is_string()) {
                    try {
                        temp = std::stoi(tnode.get<std::string>());
                    } catch (...) {
                        temp = -1;
                    }
                }
            }
            if (temp >= 0) {
                std::string gcode = "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=" + std::to_string(temp);
                send_gcode_async(dev_id, gcode, [this, dev_id, temp](bool success) {
                    if (!success)
                        return;
                    nlohmann::json updates;
                    updates["heater_bed"]["target"] = static_cast<double>(temp);
                    update_status_cache(updates);
                    nlohmann::json message;
                    {
                        std::lock_guard<std::recursive_mutex> lock(payload_mutex);
                        message = build_print_payload_locked();
                    }
                    dispatch_message(dev_id, message.dump());
                });
                return BAMBU_NETWORK_SUCCESS;
            }
        }

        // Nozzle temperature - UI sends "target_temp" and "extruder_index" fields
        if (cmd == "set_nozzle_temp") {
            int temp = -1;
            if (json["print"].contains("target_temp")) {
                const auto& tnode = json["print"]["target_temp"];
                if (tnode.is_number()) {
                    temp = tnode.get<int>();
                } else if (tnode.is_string()) {
                    try {
                        temp = std::stoi(tnode.get<std::string>());
                    } catch (...) {
                        temp = -1;
                    }
                }
            }
            if (temp >= 0) {
                int extruder_idx = 0; // Default to main extruder
                if (json["print"].contains("extruder_index") && json["print"]["extruder_index"].is_number()) {
                    extruder_idx = json["print"]["extruder_index"].get<int>();
                }
                std::string heater = (extruder_idx == 0) ? "extruder" : "extruder" + std::to_string(extruder_idx);
                std::string gcode  = "SET_HEATER_TEMPERATURE HEATER=" + heater + " TARGET=" + std::to_string(temp);
                send_gcode_async(dev_id, gcode, [this, dev_id, temp, heater](bool success) {
                    if (!success)
                        return;
                    nlohmann::json updates;
                    updates[heater]["target"] = static_cast<double>(temp);
                    update_status_cache(updates);
                    nlohmann::json message;
                    {
                        std::lock_guard<std::recursive_mutex> lock(payload_mutex);
                        message = build_print_payload_locked();
                    }
                    dispatch_message(dev_id, message.dump());
                });
                return BAMBU_NETWORK_SUCCESS;
            }
        }

        if (cmd == "home") {
            send_gcode_async(dev_id, "G28");
            return BAMBU_NETWORK_SUCCESS;
        }
    }

    return BAMBU_NETWORK_SUCCESS;
}

bool MoonrakerPrinterAgent::init_device_info(const std::string& dev_id, const std::string& dev_ip, const std::string& username, const std::string& password, bool use_ssl, const std::string& port)
{
    device_info         = MoonrakerDeviceInfo{};
    auto* preset_bundle = GUI::wxGetApp().preset_bundle;
    if (!preset_bundle) {
        return false;
    }

    auto&       preset      = preset_bundle->printers.get_edited_preset();
    const auto& printer_cfg = preset.config;

    device_info.dev_ip     = dev_ip;
    device_info.api_key    = password;
    device_info.model_name = printer_cfg.opt_string("printer_model");
    device_info.model_id   = preset.get_printer_type(preset_bundle);
    device_info.base_url   = normalize_base_url(use_ssl, dev_ip, port);
    device_info.dev_id     = dev_id;
    device_info.version    = "";
    device_info.dev_name   = device_info.dev_id;

    return true;
}

bool MoonrakerPrinterAgent::get_json(const std::string&           url,
                                     const std::string&           api_key,
                                     const std::function<bool()>& cancelled,
                                     nlohmann::json&              json,
                                     std::string&                 error) const
{
    std::string response_body;
    bool        success = false;
    std::string http_error;

    auto http = Http::get(url);
    if (!api_key.empty()) {
        http.header("X-Api-Key", api_key);
    }
    const std::shared_ptr<ConnectLifetime> life = connect_lifetime;
    if (!life->alive.load()) {
        error = "Connection cancelled";
        return false;
    }
    auto should_cancel = [life, cancelled]() {
        return !life->alive.load() || life->http_abort.load() || (cancelled && cancelled());
    };
    {
        std::lock_guard<std::mutex> lock(life->http_mutex);
        life->active_http = &http;
        if (!life->alive.load() || life->http_abort.load())
            http.cancel();
    }
    http.timeout_connect(5)
        .timeout_max(10)
        .on_progress(cancel_when(should_cancel))
        .on_complete([&](std::string body, unsigned status) {
            if (status == 200) {
                response_body = body;
                success       = true;
            } else {
                http_error = "HTTP error: " + std::to_string(status);
            }
        })
        .on_error([&](std::string body, std::string err, unsigned status) {
            http_error = err;
            if (status > 0) {
                http_error += " (HTTP " + std::to_string(status) + ")";
            }
        })
        .perform_sync();
    {
        std::lock_guard<std::mutex> lock(life->http_mutex);
        if (life->active_http == &http)
            life->active_http = nullptr;
    }
    if (!life->alive.load()) {
        error = "Connection cancelled";
        return false;
    }

    if (!success) {
        error = http_error.empty() ? "Connection failed" : http_error;
        return false;
    }

    json = nlohmann::json::parse(response_body, nullptr, false, true);
    if (json.is_discarded()) {
        error = "Invalid JSON response";
        return false;
    }
    return true;
}

bool MoonrakerPrinterAgent::fetch_device_info(const std::string&           base_url,
                                              const std::string&           api_key,
                                              MoonrakerDeviceInfo&         info,
                                              std::string&                 error,
                                              const std::function<bool()>& cancelled) const
{
    const std::shared_ptr<ConnectLifetime> life = connect_lifetime;
    if (!life->alive.load()) {
        error = "Connection cancelled";
        return false;
    }

    nlohmann::json json;
    if (!get_json(join_url(base_url, "/server/info"), api_key, cancelled, json, error)) {
        return false;
    }
    if (!life->alive.load()) {
        error = "Connection cancelled";
        return false;
    }

    nlohmann::json result = json.contains("result") ? json["result"] : json;
    info.dev_name         = result.value("machine_name", result.value("hostname", ""));
    info.version          = result.value("moonraker_version", "");
    info.klippy_state     = result.value("klippy_state", "");

    // CoPrint identity. A missing endpoint is normal on other Moonraker printers.
    auto apply_identity = [&](const nlohmann::json& coprint_result) {
        const std::string manufacturer = coprint_result.value("manufacturer", "");
        const std::string model        = coprint_result.value("model", "");
        const std::string device_name  = coprint_result.value("device_name", "");
        const std::string printer_type = coprint_result.value("printer_type", "");
        const std::string identity     = manufacturer + " " + model + " " + device_name + " " + printer_type;
        const bool is_coprint_brand =
            boost::icontains(manufacturer, "Co Print") || boost::icontains(manufacturer, "CoPrint") || boost::icontains(manufacturer, "co-print");
        const bool is_quadro = boost::icontains(model, "Quadro") || boost::icontains(model, "quadorya") ||
                               boost::icontains(device_name, "Quadro") || boost::icontains(device_name, "quadorya") ||
                               boost::icontains(printer_type, "Quadro") || boost::icontains(identity, "quadorya");
        const bool is_chromaset = boost::icontains(model, "ChromaSet") || boost::icontains(model, "Chroma Set") ||
                                  boost::icontains(model, "chromahead") || boost::icontains(device_name, "ChromaSet") ||
                                  boost::icontains(device_name, "chromahead") || boost::icontains(printer_type, "ChromaSet");
        if (is_quadro || (is_coprint_brand && boost::icontains(identity, "quadro"))) {
            if (info.dev_name.empty() || boost::iequals(info.dev_name, "Co-Print-Quadro"))
                info.dev_name = "Co Print Quadro";
            return true;
        }
        if (is_chromaset || (is_coprint_brand && boost::icontains(identity, "chroma"))) {
            if (info.dev_name.empty() || boost::iequals(info.dev_name, "Co-Print-ChromaSet"))
                info.dev_name = "Co Print ChromaSet";
            return true;
        }
        if (!device_name.empty() && info.dev_name.empty())
            info.dev_name = device_name;
        return false;
    };

    PrinterIdentityInput identity;
    identity.moonraker_answered = true;
    identity.klippy_ready = info.klippy_state == "ready";
    nlohmann::json coprint_json;
    std::string identity_error;
    if (!life->alive.load()) {
        error = "Connection cancelled";
        return false;
    }
    if (get_json(join_url(base_url, "/machine/coprint/info"), api_key, cancelled, coprint_json, identity_error)) {
        identity.info_outcome = CoprintInfoOutcome::Ok;
        nlohmann::json coprint_result = coprint_json.contains("result") ? coprint_json["result"] : coprint_json;
        const std::string manufacturer = coprint_result.value("manufacturer", "");
        identity.info_manufacturer_is_coprint = printer_identity_manufacturer_is_coprint(manufacturer);
        identity.info_model = coprint_result.value("model", "") + " " +
                              coprint_result.value("device_name", "") + " " +
                              coprint_result.value("printer_type", "");
        apply_identity(coprint_result);
    } else if (identity_error.find("HTTP error: 404") != std::string::npos ||
               identity_error.find("HTTP 404") != std::string::npos) {
        identity.info_outcome = CoprintInfoOutcome::NotFound;
    } else {
        identity.info_outcome = CoprintInfoOutcome::Failed;
    }
    if (!life->alive.load()) {
        error = "Connection cancelled";
        return false;
    }
    const bool info_named_model =
        identity.info_outcome == CoprintInfoOutcome::Ok &&
        identity.info_manufacturer_is_coprint &&
        printer_identity_is_definite(printer_identity_from_model_text(identity.info_model));
    const bool info_blocks_fallback =
        identity.info_outcome == CoprintInfoOutcome::Failed ||
        (identity.info_outcome == CoprintInfoOutcome::Ok && !identity.info_manufacturer_is_coprint);
    if (!info_named_model && !info_blocks_fallback) {
        nlohmann::json objects_json;
        if (get_json(join_url(base_url, "/printer/objects/list"), api_key, cancelled, objects_json, identity_error)) {
            nlohmann::json objects_result = objects_json.contains("result") ? objects_json["result"] : objects_json;
            const auto& objects = objects_result.contains("objects") ? objects_result["objects"] : nlohmann::json();
            if (objects.is_array()) {
                identity.objects_list_available = true;
                for (const auto& object_name : objects) {
                    if (object_name.is_string())
                        printer_identity_note_object(object_name.get<std::string>(), identity);
                }
            }
        }
    }

    const PrinterIdentityKind resolved = resolve_printer_identity(identity);
    info.identity_confirmed = printer_identity_is_definite(resolved);
    if (info.identity_confirmed) {
        info.model_id = printer_identity_model_id(resolved);
        info.model_name = resolved == PrinterIdentityKind::Quadro ? "Co Print Quadro" : "Co Print ChromaSet";
    }

    return true;
}

bool MoonrakerPrinterAgent::query_printer_status(const std::string&           base_url,
                                                 const std::string&           api_key,
                                                 nlohmann::json&              status,
                                                 std::string&                 error,
                                                 const std::function<bool()>& cancelled) const
{
    const std::shared_ptr<ConnectLifetime> life = connect_lifetime;
    if (!life->alive.load()) {
        error = "Connection cancelled";
        return false;
    }

    nlohmann::json json;
    if (!get_json(join_url(base_url, "/printer/objects/query?print_stats&virtual_sdcard&extruder&heater_bed&fan&toolhead&gcode_move"), api_key, cancelled, json,
                  error)) {
        return false;
    }
    if (!life->alive.load()) {
        error = "Connection cancelled";
        return false;
    }

    if (!json.contains("result") || !json["result"].contains("status")) {
        error = "Unexpected JSON structure";
        return false;
    }

    status = json["result"]["status"];
    return true;
}

void MoonrakerPrinterAgent::send_gcode_async(const std::string& dev_id, const std::string& gcode,
                                             std::function<void(bool)> on_result) const
{
    (void) dev_id;
    const std::string base_url = device_info.base_url;
    const std::string api_key  = device_info.api_key;
    auto http = Http::post(join_url(base_url, "/printer/gcode/script"));
    if (!api_key.empty()) {
        http.header("X-Api-Key", api_key);
    }
    http.header("Content-Type", "application/json")
        .set_post_body(nlohmann::json{{"script", gcode}}.dump())
        .timeout_connect(5)
        .timeout_max(10)
        .on_complete([on_result](std::string body, unsigned status_code) {
            (void) body;
            const bool success = status_code == 200;
            if (!success) {
                BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: send_gcode failed: HTTP error " << status_code;
            }
            if (on_result) {
                on_result(success);
            }
        })
        .on_error([on_result](std::string body, std::string err, unsigned status_code) {
            (void) body;
            std::string error = err;
            if (status_code > 0) {
                error += " (HTTP " + std::to_string(status_code) + ")";
            }
            BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: send_gcode failed: " << error;
            if (on_result) {
                on_result(false);
            }
        })
        .perform();
}

bool MoonrakerPrinterAgent::send_gcode_sync(const std::string& dev_id, const std::string& gcode) const
{
    const std::string script = sanitize_klipper_gcode(gcode);

    nlohmann::json payload;
    payload["script"]       = script;
    std::string payload_str = payload.dump();

    std::string response_body;
    bool        success = false;
    std::string http_error;

    auto http = Http::post(join_url(device_info.base_url, "/printer/gcode/script"));
    if (!device_info.api_key.empty()) {
        http.header("X-Api-Key", device_info.api_key);
    }
    http.header("Content-Type", "application/json")
        .set_post_body(payload_str)
        .timeout_connect(5)
        .timeout_max(10)
        .on_complete([&](std::string body, unsigned status_code) {
            if (status_code == 200) {
                response_body = body;
                success       = true;
            } else {
                http_error = "HTTP error: " + std::to_string(status_code);
            }
        })
        .on_error([&](std::string body, std::string err, unsigned status_code) {
            http_error = err;
            if (status_code > 0) {
                http_error += " (HTTP " + std::to_string(status_code) + ")";
            }
        })
        .perform_sync();

    if (!success) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: send_gcode failed: " << http_error;
        return false;
    }

    return true;
}

bool MoonrakerPrinterAgent::fetch_object_list(const std::string&     base_url,
                                              const std::string&     api_key,
                                              std::set<std::string>& objects,
                                              std::string&           error) const
{
    nlohmann::json json;
    // Gives up once the status stream, the only caller, stops
    if (!get_json(join_url(base_url, "/printer/objects/list"), api_key, [this] { return ws_stop.load(); }, json, error)) {
        return false;
    }

    nlohmann::json result = json.contains("result") ? json["result"] : json;
    if (!result.contains("objects") || !result["objects"].is_array()) {
        error = "Unexpected JSON structure";
        return false;
    }

    objects.clear();
    for (const auto& entry : result["objects"]) {
        if (entry.is_string()) {
            objects.insert(entry.get<std::string>());
        }
    }

    return !objects.empty();
}

bool MoonrakerPrinterAgent::fetch_has_free_storage(const std::string& base_url,
                                                   const std::string& api_key,
                                                   bool&              has_free,
                                                   std::string&       error) const
{
    nlohmann::json json;
    // Gives up once the status stream, the only caller, stops
    if (!get_json(join_url(base_url, "/server/files/directory?path=gcodes"), api_key, [this] { return ws_stop.load(); }, json, error)) {
        return false;
    }

    const nlohmann::json& result = json.contains("result") ? json["result"] : json;
    if (!result.contains("disk_usage") || !result["disk_usage"].is_object() || !result["disk_usage"].contains("free") ||
        !result["disk_usage"]["free"].is_number()) {
        error = "No disk usage in the directory listing";
        return false;
    }

    has_free = result["disk_usage"]["free"].get<double>() > 0;
    return true;
}


bool MoonrakerPrinterAgent::fetch_camera_streams(const std::string& base_url,
                                                 const std::string& api_key,
                                                 nlohmann::json&    streams,
                                                 std::string&       error) const
{
    std::string response_body;
    bool        success = false;
    std::string http_error;

    auto http = Http::get(join_url(base_url, "/server/webcams/list"));
    if (!api_key.empty()) {
        http.header("X-Api-Key", api_key);
    }
    const std::shared_ptr<ConnectLifetime> life = connect_lifetime;
    if (!life->alive.load()) {
        error = "Connection cancelled";
        return false;
    }
    auto should_cancel = [life]() {
        return !life->alive.load() || life->http_abort.load();
    };
    {
        std::lock_guard<std::mutex> lock(life->http_mutex);
        life->active_http = &http;
        if (!life->alive.load() || life->http_abort.load())
            http.cancel();
    }
    http.timeout_connect(5)
        .timeout_max(10)
        .on_progress(cancel_when(should_cancel))
        .on_complete([&](std::string body, unsigned status) {
            if (status == 200) {
                response_body = body;
                success       = true;
            } else {
                http_error = "HTTP error: " + std::to_string(status);
            }
        })
        .on_error([&](std::string body, std::string err, unsigned status) {
            http_error = err;
            if (status > 0) {
                http_error += " (HTTP " + std::to_string(status) + ")";
            }
        })
        .perform_sync();
    {
        std::lock_guard<std::mutex> lock(life->http_mutex);
        if (life->active_http == &http)
            life->active_http = nullptr;
    }
    if (!life->alive.load()) {
        error = "Connection cancelled";
        return false;
    }

    if (!success) {
        error = http_error.empty() ? "Connection failed" : http_error;
        return false;
    }

    auto json = nlohmann::json::parse(response_body, nullptr, false, true);
    if (json.is_discarded()) {
        error = "Invalid JSON response";
        return false;
    }

    nlohmann::json result = json.contains("result") ? json["result"] : json;
    if (!result.contains("webcams") || !result["webcams"].is_array()) {
        error = "Unexpected JSON structure";
        return false;
    }

    streams = nlohmann::json::array();
    for (const auto& webcam : result["webcams"]) {
        if (!webcam.is_object())
            continue;

        std::string stream_url = webcam.value("stream_url", webcam.value("streamUrl", ""));
        std::string snapshot_url = webcam.value("snapshot_url", webcam.value("snapshotUrl", ""));
        if (stream_url.empty())
            continue;

        auto make_absolute = [this, &base_url](std::string url) {
            if (url.empty() || boost::istarts_with(url, "http://") || boost::istarts_with(url, "https://"))
                return url;
            // Relative paths (e.g. /webcam/?action=stream) are served by nginx on port 80,
            // not the Moonraker API port. Strip the port so the URL resolves correctly.
            if (!url.empty() && url[0] == '/') {
                std::string web_base = base_url;
                size_t proto_end = web_base.find("://");
                if (proto_end != std::string::npos) {
                    size_t colon = web_base.find(':', proto_end + 3);
                    if (colon != std::string::npos)
                        web_base = web_base.substr(0, colon);
                }
                return join_url(web_base, url);
            }
            return join_url(base_url, url);
        };

        nlohmann::json stream;
        stream["name"]         = webcam.value("name", webcam.value("display_name", "Camera"));
        stream["stream_url"]   = make_absolute(stream_url);
        stream["snapshot_url"] = make_absolute(snapshot_url);
        stream["service"]      = webcam.value("service", webcam.value("source", "moonraker"));
        stream["enabled"]      = webcam.value("enabled", true);
        stream["local_only"]   = true;
        streams.push_back(stream);
    }

    return !streams.empty();
}

int MoonrakerPrinterAgent::send_version_info(const std::string& dev_id)
{
    nlohmann::json payload;
    payload["info"]["command"] = "get_version";
    payload["info"]["result"]  = "success";
    payload["info"]["module"]  = nlohmann::json::array();

    nlohmann::json module;
    module["name"]         = "ota";
    module["sw_ver"]       = device_info.version;
    module["product_name"] = "Moonraker";
    payload["info"]["module"].push_back(module);

    dispatch_message(dev_id, payload.dump());
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::send_access_code(const std::string& dev_id)
{
    nlohmann::json payload;
    payload["system"]["command"]     = "get_access_code";
    payload["system"]["access_code"] = device_info.api_key;
    dispatch_message(dev_id, payload.dump());
    return BAMBU_NETWORK_SUCCESS;
}

void MoonrakerPrinterAgent::announce_printhost_device()
{
    OnMsgArrivedFn ssdp_fn;
    {
        std::lock_guard<std::recursive_mutex> lock(state_mutex);
        ssdp_fn = on_ssdp_msg_fn;
        if (!ssdp_fn || device_info.dev_id.empty() || device_info.dev_ip.empty() || device_info.base_url.empty()) {
            return;
        }
    }

    std::string dev_name = device_info.dev_name;
    std::string model_id = device_info.model_id;
    if (dev_name.empty())
        dev_name = device_info.model_name.empty() ? "Moonraker Printer" : device_info.model_name;

    if (dev_name.empty() || dev_name == device_info.dev_id)
        dev_name = device_info.model_name.empty() ? "Moonraker Printer" : device_info.model_name;

    AppConfig* app_config = nullptr;
    if (wxTheApp != nullptr)
        app_config = GUI::wxGetApp().app_config;
    if (app_config != nullptr) {
        const std::string access_code = device_info.api_key.empty() ? "88888888" : device_info.api_key;
        app_config->set_str("access_code", device_info.dev_id, access_code);
        app_config->set_str("user_access_code", device_info.dev_id, access_code);

        const bool has_stable_coprint_identity =
            device_info.identity_confirmed &&
            (model_id == "Co_Print_ChromaSet" || model_id == "Co_Print_Quadro");
        if (!device_info.dev_id.empty() && has_stable_coprint_identity) {
            const auto saved = app_config->get_local_machines().find(device_info.dev_id);
            const std::string saved_type = saved == app_config->get_local_machines().end()
                ? std::string() : saved->second.printer_type;
            const PrinterIdentityKind resolved = model_id == "Co_Print_Quadro"
                ? PrinterIdentityKind::Quadro : PrinterIdentityKind::ChromaSet;
            const bool already_saved = saved != app_config->get_local_machines().end();
            if ((already_saved && (registered_printer_type_changed(saved_type, resolved) || saved_type.empty())) ||
                (!already_saved && model_id == "Co_Print_Quadro")) {
                Slic3r::BBLocalMachine local_machine;
                local_machine.dev_id       = device_info.dev_id;
                local_machine.dev_ip       = device_info.dev_ip.empty() ? device_info.dev_id : device_info.dev_ip;
                local_machine.dev_name     = dev_name;
                local_machine.printer_type = model_id;
                if (saved != app_config->get_local_machines().end()) {
                    local_machine.printer_agent_id = saved->second.printer_agent_id;
                    local_machine.access_code = saved->second.access_code;
                    local_machine.ca_file = saved->second.ca_file;
                }
                app_config->update_local_machine(local_machine);
            }
        }
    }

    // Keep the in-memory MachineObject in sync. update_local_machine above only
    // writes AppConfig; the sidebar reads MachineObject::get_dev_name().
    {
        const std::string apply_dev_id = device_info.dev_id;
        const std::string apply_name   = dev_name;
        const std::string apply_type   = device_info.identity_confirmed ? model_id : std::string();
        QueueOnMainFn queue_fn;
        {
            std::lock_guard<std::recursive_mutex> lock(state_mutex);
            queue_fn = queue_on_main_fn;
        }
        auto apply_identity = [apply_dev_id, apply_name, apply_type]() {
            if (wxTheApp == nullptr)
                return;
            auto *dev_manager = GUI::wxGetApp().getDeviceManager();
            if (dev_manager == nullptr || apply_dev_id.empty())
                return;
            MachineObject *obj = dev_manager->get_my_machine(apply_dev_id);
            if (obj == nullptr)
                obj = dev_manager->get_local_machine(apply_dev_id);
            if (obj == nullptr)
                return;

            const std::string current = obj->get_dev_name();
            auto is_factory_slug = [](const std::string &name) {
                std::string compact;
                compact.reserve(name.size());
                for (unsigned char ch : name) {
                    if (std::isalnum(ch))
                        compact += static_cast<char>(std::tolower(ch));
                }
                return compact == "coprintquadro" || compact == "quadro" ||
                       compact == "coprintchromaset" || compact == "chromaset" || compact == "chromahead";
            };
            const bool placeholder =
                current.empty() ||
                boost::iequals(current, "Unknown Printer") ||
                boost::iequals(current, "Moonraker Printer") ||
                boost::iequals(current, "Moonraker") ||
                boost::iequals(current, "CO-PRINT") ||
                current.find(':') != std::string::npos;
            bool changed = false;
            if (!apply_name.empty() && current != apply_name &&
                (placeholder || is_factory_slug(current) ||
                 boost::icontains(current, "quadorya") || boost::icontains(current, "chromahead"))) {
                obj->set_dev_name(apply_name);
                changed = true;
            }
            if (apply_type == "Co_Print_Quadro" || apply_type == "Co_Print_ChromaSet") {
                const PrinterIdentityKind resolved = apply_type == "Co_Print_Quadro"
                    ? PrinterIdentityKind::Quadro : PrinterIdentityKind::ChromaSet;
                if (registered_printer_type_changed(obj->printer_type, resolved)) {
                    obj->printer_type = apply_type;
                    changed = true;
                }
            }
            if (changed)
                DeviceManager::update_local_machine(*obj);
        };
        if (queue_fn)
            queue_fn(apply_identity);
        else
            apply_identity();
    }

    nlohmann::json payload;
    payload["dev_name"]     = dev_name;
    payload["dev_id"]       = device_info.dev_id;
    std::string announce_ip = Http::get_host_header_value(device_info.base_url);
    if (announce_ip.empty())
        announce_ip = device_info.dev_ip;
    if (announce_ip.empty())
        announce_ip = device_info.dev_id;
    if (announce_ip.empty()) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: skip SSDP announce with empty identity";
        return;
    }
    payload["dev_ip"]       = announce_ip;
    payload["dev_type"]     = device_info.identity_confirmed ? model_id : std::string();
    payload["dev_signal"]   = "0";
    payload["connect_type"] = "lan";
    payload["bind_state"]   = "free";
    payload["sec_link"]     = "secure";
    payload["ssdp_version"] = "v1";

    ssdp_fn(payload.dump());

    {
        std::lock_guard<std::recursive_mutex> lock(state_mutex);
        ssdp_announced_host = device_info.base_url;
        ssdp_announced_id   = device_info.dev_id;

        // Set this as the selected machine if nothing is currently selected
        if (selected_machine.empty()) {
            selected_machine = device_info.dev_id;
        }
    }
}

void MoonrakerPrinterAgent::dispatch_local_connect(int state, const std::string& dev_id, const std::string& msg)
{
    OnLocalConnectedFn local_fn;
    QueueOnMainFn      queue_fn;
    {
        std::lock_guard<std::recursive_mutex> lock(state_mutex);
        local_fn = on_local_connect_fn;
        queue_fn = queue_on_main_fn;
    }
    if (!local_fn) {
        return;
    }

    auto dispatch = [state, dev_id, msg, local_fn]() { local_fn(state, dev_id, msg); };
    if (queue_fn) {
        queue_fn(dispatch);
    } else {
        dispatch();
    }
}

void MoonrakerPrinterAgent::dispatch_printer_connected(const std::string& dev_id)
{
    OnPrinterConnectedFn connected_fn;
    QueueOnMainFn        queue_fn;
    {
        std::lock_guard<std::recursive_mutex> lock(state_mutex);
        connected_fn = on_printer_connected_fn;
        queue_fn     = queue_on_main_fn;
    }
    if (!connected_fn) {
        return;
    }

    auto dispatch = [dev_id, connected_fn]() { connected_fn(dev_id); };
    if (queue_fn) {
        queue_fn(dispatch);
    } else {
        dispatch();
    }
}

bool MoonrakerPrinterAgent::fetch_file_metadata(const std::string& base_url,
                                                 const std::string& api_key,
                                                 const std::string& filename,
                                                 nlohmann::json&    metadata,
                                                 std::string&       error) const
{
    if (filename.empty()) {
        error = "Empty filename";
        return false;
    }

    std::string encoded;
    for (unsigned char c : filename) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '/')
            encoded += c;
        else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            encoded += buf;
        }
    }

    std::string response_body;
    bool        success = false;
    auto        http    = Http::get(join_url(base_url, "/server/files/metadata?filename=" + encoded));
    if (!api_key.empty())
        http.header("X-Api-Key", api_key);
    http.timeout_connect(5)
        .timeout_max(10)
        .on_complete([&](std::string body, unsigned status) {
            if (status == 200) { response_body = body; success = true; }
            else { error = "HTTP " + std::to_string(status); }
        })
        .on_error([&](std::string body, std::string err, unsigned) { error = err; })
        .perform_sync();

    if (!success)
        return false;

    auto json = nlohmann::json::parse(response_body, nullptr, false, true);
    if (json.is_discarded()) { error = "Invalid JSON"; return false; }

    metadata = json.contains("result") ? json["result"] : json;
    return true;
}

void MoonrakerPrinterAgent::start_status_stream(const std::string& dev_id, const std::string& base_url, const std::string& api_key)
{
    stop_status_stream();
    if (base_url.empty()) {
        return;
    }

    std::lock_guard<std::mutex> lock(ws_abort_mutex);
    ws_stop.store(false);
    ws_thread = std::thread(
        [this, dev_id, base_url, api_key, timings = ws_timings]() { run_status_stream(dev_id, base_url, api_key, timings); });
}

void MoonrakerPrinterAgent::stop_status_stream()
{
    std::thread stopped;
    {
        std::lock_guard<std::mutex> lock(ws_abort_mutex);
        ws_stop.store(true);
        if (ws_abort) {
            ws_abort();
        }
        // A callback on the stream thread can stop the stream, which then ends on its own and is joined later, outside connect_mutex
        if (ws_thread.get_id() != std::this_thread::get_id()) {
            stopped = std::move(ws_thread);
        }
    }
    if (stopped.joinable()) {
        stopped.join();
    }
}

void MoonrakerPrinterAgent::join_stopped_status_stream()
{
    std::thread stopped;
    {
        std::lock_guard<std::mutex> lock(ws_abort_mutex);
        // A running stream belongs to a newer connection, so only one that is already stopping is joined
        if (ws_stop.load() && ws_thread.get_id() != std::this_thread::get_id()) {
            stopped = std::move(ws_thread);
        }
    }
    if (stopped.joinable()) {
        stopped.join();
    }
}

void MoonrakerPrinterAgent::run_status_stream(std::string dev_id, std::string base_url, std::string api_key, StatusStreamTimings timings)
{
    WsEndpoint endpoint;
    if (!parse_ws_endpoint(base_url, endpoint)) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: websocket endpoint invalid for base_url=" << base_url;
        return;
    }
    net::io_context       ioc;
    net::steady_timer     backoff{ioc};
    std::function<void()> abort_connection; // Set while a connection attempt runs
    const auto            run = [&](auto&& initiate) { return run_until_done(ioc, ws_stop, initiate); };

    // Registered under the lock stop_status_stream() takes, so a stop either finds this abort or has already set ws_stop
    {
        std::lock_guard<std::mutex> lock(ws_abort_mutex);
        if (ws_stop.load()) {
            return;
        }
        ws_abort = [&] {
            net::post(ioc, [&] {
                backoff.cancel();
                if (abort_connection) {
                    abort_connection();
                }
            });
        };
    }
    const ScopeGuard clear_abort([this] {
        std::lock_guard<std::mutex> lock(ws_abort_mutex);
        ws_abort = nullptr;
    });

    // Reconnection logic
    ws_reconnect_requested.store(false); // Reset reconnect flag
    ws_resubscribe_requested.store(false);
    int retry_count = 0;

    auto stream_still_current = [this]() { return !ws_stop.load(); };

    // Runs one connection over a plain or TLS stream, and returns whether it was lost rather than closed cleanly
    const auto run_connection = [&](auto& ws) {
        constexpr bool secure = !std::is_same_v<std::decay_t<decltype(ws.next_layer())>, beast::tcp_stream>;
        bool connection_lost = false; // Flag to distinguish clean shutdown from unexpected disconnect

        tcp::resolver                        resolver{ioc};
        beast::tcp_stream&                   stream = beast::get_lowest_layer(ws);
        net::steady_timer                    close_deadline{ioc};
        bool                                 closing          = false;
        bool                                 deadline_pending = false;
        auto                                 last_message     = std::chrono::steady_clock::now();
        // Sends a close frame if the websocket is open, and drops the socket when the printer has not answered within timings.close
        const auto close_politely = [&](websocket::close_code code) {
            if (!ws.is_open() || closing) {
                return;
            }
            closing          = true;
            deadline_pending = true;
            close_deadline.expires_after(timings.close);
            close_deadline.async_wait([&](beast::error_code ec) {
                deadline_pending = false;
                if (!ec) {
                    beast::error_code ignored;
                    stream.socket().close(ignored);
                }
            });
            ws.async_close(code, [&](beast::error_code) {
                closing = false;
                close_deadline.cancel();
            });
        };
        abort_connection = [&] {
            // Beast reports a closing websocket as not open, and dropping its socket would cut off the close frame
            if (closing) {
                return;
            }
            if (ws.is_open()) {
                close_politely(websocket::close_code::going_away);
            } else {
                beast::error_code ignored;
                stream.socket().close(ignored);
            }
        };
        const ScopeGuard clear_connection_abort([&] { abort_connection = nullptr; });

        try {
            const beast::error_code connect_ec =
                connect_until_done(ioc, stream, resolver.resolve(endpoint.host, endpoint.port), std::chrono::seconds(5), ws_stop);
            if (connect_ec) {
                throw beast::system_error{connect_ec};
            }
            // Clears the connect deadline, which would otherwise close the socket 5 s after connecting
            stream.expires_never();
            if constexpr (secure) {
                // Server name indication carries a host name only, never an address
                beast::error_code not_address;
                net::ip::make_address(endpoint.host, not_address);
                if (not_address && !SSL_set_tlsext_host_name(ws.next_layer().native_handle(), endpoint.host.c_str())) {
                    throw beast::system_error{beast::error_code(static_cast<int>(::ERR_get_error()), net::error::get_ssl_category())};
                }
                stream.expires_after(timings.handshake);
                if (const auto ec = run([&](auto&& handler) { ws.next_layer().async_handshake(ssl::stream_base::client, handler); })) {
                    throw beast::system_error{ec};
                }
                stream.expires_never();
            }

            websocket::stream_base::timeout timeouts{};
            timeouts.handshake_timeout = timings.handshake;
            timeouts.idle_timeout      = timings.idle;
            timeouts.keep_alive_pings  = true;
            ws.set_option(timeouts);
            // Beast pings on a fixed schedule, so the heartbeat also checks how long the printer has sent no message
            ws.control_callback([&](websocket::frame_type kind, beast::string_view) {
                if (kind == websocket::frame_type::pong && !closing &&
                    std::chrono::steady_clock::now() - last_message >= timings.heartbeat) {
                    send_heartbeat_if_due(dev_id, timings.heartbeat);
                }
            });
            ws.set_option(websocket::stream_base::decorator([&](websocket::request_type& req) {
                req.set(http::field::user_agent, "CoPrintSlicer");
                if (!api_key.empty()) {
                    req.set("X-Api-Key", api_key);
                }
            }));

            std::string host_header = endpoint.host;
            if (!endpoint.port.empty() && endpoint.port != (secure ? "443" : "80")) {
                host_header += ":" + endpoint.port;
            }
            if (const auto ec = run([&](auto&& handler) { ws.async_handshake(host_header, endpoint.target, handler); })) {
                throw beast::system_error{ec};
            }
            ws.text(true);
            ws_connected.store(true);

            // Send client identification
            nlohmann::json identify;
            identify["jsonrpc"]               = "2.0";
            identify["method"]                = "server.connection.identify";
            identify["params"]["client_name"] = "CoPrintSlicer";
            identify["params"]["version"]     = MoonrakerPrinterAgent_VERSION;
            identify["params"]["type"]        = "agent";
            identify["params"]["url"]         = "https://github.com/SoftFever/CoPrintSlicer";
            identify["id"]                    = 0;
            const std::string identify_payload = identify.dump();
            if (const auto ec = run([&](auto&& handler) { ws.async_write(net::buffer(identify_payload), handler); })) {
                throw beast::system_error{ec};
            }

            auto build_subscribe_payload = [&]() {
                std::set<std::string> subscribe_objects = {"print_stats", "virtual_sdcard"};
                std::set<std::string> available_objects;
                std::string           list_error;
                if (fetch_object_list(base_url, api_key, available_objects, list_error)) {
                    {
                        std::lock_guard<std::recursive_mutex> lock(payload_mutex);
                        this->available_objects = std::move(available_objects);
                    }

                    if (this->available_objects.count("heater_bed") != 0) {
                        subscribe_objects.insert("heater_bed");
                    }
                    if (this->available_objects.count("fan") != 0) {
                        subscribe_objects.insert("fan");
                    }

                    // Per-tool cooling fans for multi-extruder printers (e.g. Quadro: fan_generic fan_t0..t3)
                    for (int i = 0; i < 4; ++i) {
                        const std::string fan_key = "fan_generic fan_t" + std::to_string(i);
                        if (this->available_objects.count(fan_key) != 0) {
                            subscribe_objects.insert(fan_key);
                        }
                    }

                    // Add toolhead for homing status
                    if (this->available_objects.count("toolhead") != 0) {
                        subscribe_objects.insert("toolhead");
                    }

                    // Add display_status for layer info (if available)
                    if (this->available_objects.count("display_status") != 0) {
                        subscribe_objects.insert("display_status");
                    }
                    if (this->available_objects.count("gcode_move") != 0) {
                        subscribe_objects.insert("gcode_move");
                    }
                    if (this->available_objects.count("idle_timeout") != 0) {
                        subscribe_objects.insert("idle_timeout");
                    }

                    for (const auto& name : this->available_objects) {
                        if (name == "extruder" || name.rfind("extruder", 0) == 0) {
                            subscribe_objects.insert(name);
                        }
                        if (name.rfind("output_pin ", 0) == 0 || name.rfind("pwm_tool ", 0) == 0) {
                            const std::string pin = name.substr(name.find(' ') + 1);
                            std::string normalized = pin;
                            boost::algorithm::to_lower(normalized);
                            if (normalized.find("light") != std::string::npos || normalized.find("led") != std::string::npos ||
                                normalized.find("camera") != std::string::npos || normalized.find("webcam") != std::string::npos)
                                subscribe_objects.insert(name);
                        }
                    }
                } else {
                    subscribe_objects.insert("extruder");
                    subscribe_objects.insert("heater_bed");
                    subscribe_objects.insert("toolhead"); // Add toolhead as fallback
                    subscribe_objects.insert("display_status");
                    subscribe_objects.insert("gcode_move");
                    subscribe_objects.insert("fan");      // Try to subscribe to fan as fallback
                    subscribe_objects.insert("idle_timeout");
                }

                nlohmann::json subscribe;
                subscribe["jsonrpc"]   = "2.0";
                subscribe["method"]    = "printer.objects.subscribe";
                nlohmann::json objects = nlohmann::json::object();
                for (const auto& name : subscribe_objects) {
                    objects[name] = nullptr;
                }
                subscribe["params"]["objects"] = std::move(objects);
                subscribe["id"]                = 1;
                return subscribe.dump();
            };

            // Queried before the subscription, so the first status push already carries the storage state
            if (!ws_stop.load()) {
                refresh_storage(base_url, api_key);
            }
            auto last_storage_check = std::chrono::steady_clock::now();

            const std::string subscribe_payload = build_subscribe_payload();
            if (const auto ec = run([&](auto&& handler) { ws.async_write(net::buffer(subscribe_payload), handler); })) {
                throw beast::system_error{ec};
            }

            // Read loop
            while (!ws_stop.load()) {
                std::vector<std::string> outbound;
                {
                    std::lock_guard<std::mutex> lock(ws_outbound_mutex);
                    outbound.swap(ws_outbound);
                }
                for (const auto& message : outbound) {
                    if (const auto write_ec = run([&](auto&& handler) { ws.async_write(net::buffer(message), handler); })) {
                        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: websocket write error: " << write_ec.message();
                        connection_lost = true;
                        break;
                    }
                }
                if (connection_lost)
                    break;
                beast::flat_buffer buffer;
                const auto         ec = run([&](auto&& handler) { ws.async_read(buffer, handler); });
                if (ws_stop.load()) {
                    break;
                }
                if (ec == websocket::error::closed) {
                    connection_lost = true;
                    break;
                }
                if (ec) {
                    BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: websocket read error: " << ec.message();
                    connection_lost = true;
                    break;
                }
                last_message = std::chrono::steady_clock::now();
                // A message shows the printer is answering, so the next drop starts the backoff from reconnect_delay
                retry_count = 0;
                handle_ws_message(dev_id, beast::buffers_to_string(buffer.data()));
                // Check if handle_ws_message triggered reconnection request
                if (ws_reconnect_requested.exchange(false)) {
                    connection_lost = true;
                    break;
                }
                if (ws_resubscribe_requested.exchange(false) && !ws_stop.load()) {
                    const std::string resubscribe_payload = build_subscribe_payload();
                    if (const auto write_ec = run([&](auto&& handler) { ws.async_write(net::buffer(resubscribe_payload), handler); })) {
                        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: websocket resubscribe error: " << write_ec.message();
                        connection_lost = true;
                        break;
                    }
                    BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: resubscribed after Klippy ready";
                }
                // Moonraker sends no free space updates, so they are re-read here; its proc stats arrive every second
                if (last_message - last_storage_check >= timings.storage_check && !ws_stop.load()) {
                    last_storage_check = last_message;
                    // Only a status the printer has reported is re-sent
                    if (refresh_storage(base_url, api_key) && ws_last_emit_ms.load() != 0) {
                        dispatch_status(dev_id);
                    }
                }
            }
            ws_connected.store(false);
            {
                std::lock_guard<std::mutex> lock(pending_ws_rpc_mutex);
                for (auto& entry : pending_ws_rpcs) {
                    if (!entry.second)
                        continue;
                    std::lock_guard<std::mutex> pending_lock(entry.second->mutex);
                    if (!entry.second->done) {
                        entry.second->ok = false;
                        entry.second->error = "WebSocket disconnected";
                        entry.second->done = true;
                        entry.second->cv.notify_all();
                    }
                }
                pending_ws_rpcs.clear();
            }
        } catch (const std::exception& e) {
            ws_connected.store(false);
            if (!ws_stop.load()) {
                BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: websocket disconnected: " << e.what();
            }
            connection_lost = true;
        }

        close_politely(ws_stop.load() ? websocket::close_code::going_away : websocket::close_code::normal);
        ioc.restart();
        // Both handlers refer to this connection, so neither may be left queued for the next one
        while ((closing || deadline_pending) && ioc.run_one() != 0) {}
        return connection_lost;
    };

    while (!ws_stop.load()) {
        bool connection_lost = false;
        if (endpoint.secure) {
            // Unverified, like the agent's HTTP requests, so a printer's self-signed certificate is accepted
            ssl::context ctx{ssl::context::tls_client};
            ctx.set_verify_mode(ssl::verify_none);
            websocket::stream<beast::ssl_stream<beast::tcp_stream>> ws{ioc, ctx};
            connection_lost = run_connection(ws);
        } else {
            websocket::stream<beast::tcp_stream> ws{ioc};
            connection_lost = run_connection(ws);
        }

        // Exit loop on clean shutdown
        if (!connection_lost) {
            break;
        }

        // Check if we should stop reconnection attempts
        if (!stream_still_current()) {
            break;
        }

        // Exponential backoff before reconnection, capped at 32 times reconnect_delay so a printer that comes back is found again
        const auto delay = timings.reconnect_delay * (1 << std::min(retry_count, 5));
        BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: Reconnecting in " << delay.count() << "ms (attempt " << (retry_count + 1) << ")";
        backoff.expires_after(delay);
        run([&](auto&& handler) { backoff.async_wait(handler); });
        retry_count++;
    }
}

void MoonrakerPrinterAgent::ingest_websocket_message(const std::string& dev_id, const std::string& payload)
{
    handle_ws_message(dev_id, payload);
}

void MoonrakerPrinterAgent::handle_ws_message(const std::string& dev_id, const std::string& payload)
{
    auto json = nlohmann::json::parse(payload, nullptr, false);
    if (json.is_discarded()) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: Invalid WebSocket message JSON";
        return;
    }

    // Fulfill pending request/response RPCs first (Print Models, metadata, etc.).
    if (json.contains("id") && json["id"].is_number_integer()) {
        const int id = json["id"].get<int>();
        std::shared_ptr<PendingWsRpc> pending;
        {
            std::lock_guard<std::mutex> lock(pending_ws_rpc_mutex);
            auto it = pending_ws_rpcs.find(id);
            if (it != pending_ws_rpcs.end()) {
                pending = it->second;
                pending_ws_rpcs.erase(it);
            }
        }
        if (pending) {
            std::lock_guard<std::mutex> lock(pending->mutex);
            if (json.contains("error")) {
                pending->ok = false;
                if (json["error"].is_object() && json["error"].contains("message") && json["error"]["message"].is_string())
                    pending->error = json["error"]["message"].get<std::string>();
                else
                    pending->error = json["error"].dump();
            } else {
                pending->ok = true;
                if (json.contains("result"))
                    pending->result = json["result"];
                else
                    pending->result = nlohmann::json();
            }
            pending->done = true;
            pending->cv.notify_all();
            return;
        }
    }

    bool updated     = false;
    bool is_critical = false; // Track if this is a critical update that bypasses throttle

    // Check for subscription response (has "result.status") - initial subscription is critical
    if (json.contains("result") && json["result"].contains("status") && json["result"]["status"].is_object()) {
        update_status_cache(json["result"]["status"]);
        updated     = true;
        is_critical = true; // Initial subscription response - dispatch immediately
    }

    // Check for status update notifications
    if (json.contains("method") && json["method"].is_string()) {
        const std::string method = json["method"].get<std::string>();
        if (method == "notify_status_update" && json.contains("params") && json["params"].is_array() &&
            !json["params"].empty()) {
            for (const auto& p : json["params"]) {
                if (p.is_object())
                    update_status_cache(p);
            }
            updated = true;
            // Note: is_critical stays false for regular status updates (telemetry)
        } else if (method == "notify_klippy_ready") {
            nlohmann::json updates;
            updates["print_stats"]["state"] = "standby";
            updates["__klippy_state"] = "ready";
            update_status_cache(updates);
            updated     = true;
            is_critical = true; // Klippy events are critical
            ws_resubscribe_requested.store(true);
        } else if (method == "notify_klippy_shutdown") {
            nlohmann::json updates;
            updates["print_stats"]["state"] = "error";
            updates["__klippy_state"] = "shutdown";
            update_status_cache(updates);
            updated     = true;
            is_critical = true; // Klippy events are critical
        }
        // Handle Klippy disconnect - update status and trigger reconnection
        else if (method == "notify_klippy_disconnected") {
            // Klippy disconnected - update status to reflect disconnect state
            nlohmann::json updates;
            updates["print_stats"]["state"] = "error";
            updates["__klippy_state"] = "disconnected";
            update_status_cache(updates);
            updated     = true;
            is_critical = true; // Klippy events are critical
            // Set flag to trigger reconnection after dispatching the status update
            ws_reconnect_requested.store(true);
            BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: Klippy disconnected, triggering reconnection";
        } else if (method == "notify_filament_changed" || method == "coprint:filament_changed") {
            BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: " << method;
            dispatch_message(dev_id, payload);
            return;
        } else if (method == "notify_loading_changed" || method == "coprint:loading_changed") {
            BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: " << method;
            dispatch_message(dev_id, payload);
            return;
        }
    }

    // Check for print state changes (critical - always dispatch immediately)
    if (updated && !is_critical) {
        std::string current_state;
        {
            std::lock_guard<std::recursive_mutex> lock(payload_mutex);
            if (status_cache.contains("print_stats") && status_cache["print_stats"].contains("state") &&
                status_cache["print_stats"]["state"].is_string()) {
                current_state = status_cache["print_stats"]["state"].get<std::string>();
            }
        }

        if (!current_state.empty() && current_state != last_print_state) {
            is_critical      = true;
            last_print_state = current_state;
        }
    }

    // Fetch file metadata when the active filename changes (thumbnail + estimated_time)
    if (updated) {
        std::string current_filename;
        {
            std::lock_guard<std::recursive_mutex> lock(payload_mutex);
            if (status_cache.contains("print_stats") &&
                status_cache["print_stats"].contains("filename") &&
                status_cache["print_stats"]["filename"].is_string())
                current_filename = status_cache["print_stats"]["filename"].get<std::string>();
        }
        if (!current_filename.empty()) {
            if (current_filename != m_metadata_attempt_filename) {
                // New file: reset retry counter and clear stale metadata
                m_metadata_attempt_filename = current_filename;
                m_metadata_retry_count      = 0;
                if (current_filename != m_last_metadata_filename) {
                    std::lock_guard<std::recursive_mutex> lock(payload_mutex);
                    status_cache.erase("__file_metadata");
                }
            }
            if (!device_info.base_url.empty() && current_filename != m_last_metadata_filename && m_metadata_retry_count < 3) {
                nlohmann::json file_meta;
                std::string    meta_error;
                if (fetch_file_metadata(device_info.base_url, device_info.api_key, current_filename, file_meta, meta_error)) {
                    m_last_metadata_filename = current_filename;
                    m_metadata_retry_count   = 0;
                    std::lock_guard<std::recursive_mutex> lock(payload_mutex);
                    status_cache["__file_metadata"] = file_meta;
                    BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: Fetched metadata for " << current_filename;
                } else {
                    m_metadata_retry_count++;
                    BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: Metadata fetch failed for " << current_filename
                                               << ": " << meta_error
                                               << " (attempt " << m_metadata_retry_count << "/3)";
                }
            }
        }
    }

    if (updated) {
        const auto now_ms           = steady_now_ms();
        const auto last_dispatch_ms = ws_last_dispatch_ms.load();

        // Dispatch if: critical change OR throttle interval elapsed
        const bool should_dispatch = is_critical || last_dispatch_ms == 0 || now_ms - last_dispatch_ms >= STATUS_UPDATE_INTERVAL_MS;

        if (should_dispatch) {
            nlohmann::json message;
            {
                std::lock_guard<std::recursive_mutex> lock(payload_mutex);
                message = build_print_payload_locked();
            }

            dispatch_message(dev_id, message.dump());
            ws_last_dispatch_ms.store(now_ms);
            ws_last_emit_ms.store(now_ms); // Also update heartbeat timer
        }
        // else: skip dispatch, cache is updated for next dispatch cycle
    }
}

void MoonrakerPrinterAgent::send_heartbeat_if_due(const std::string& dev_id, std::chrono::milliseconds interval)
{
    const auto now_ms  = steady_now_ms();
    const auto last_ms = ws_last_emit_ms.load();
    // Re-sends only a status the printer has reported at least once
    if (last_ms == 0 || now_ms - last_ms < static_cast<uint64_t>(interval.count())) {
        return;
    }
    dispatch_status(dev_id);
}

void MoonrakerPrinterAgent::dispatch_status(const std::string& dev_id)
{
    nlohmann::json message;
    {
        std::lock_guard<std::recursive_mutex> lock(payload_mutex);
        message = build_print_payload_locked();
    }
    dispatch_message(dev_id, message.dump());
    ws_last_emit_ms.store(steady_now_ms());
}

bool MoonrakerPrinterAgent::refresh_storage(const std::string& base_url, const std::string& api_key)
{
    bool        has_free = false;
    std::string error;
    // Storage that could not be checked counts as unavailable
    if (!fetch_has_free_storage(base_url, api_key, has_free, error)) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: storage query failed: " << error;
    }
    return has_storage.exchange(has_free) != has_free;
}

void MoonrakerPrinterAgent::update_status_cache(const nlohmann::json& updates)
{
    if (!updates.is_object()) {
        return;
    }

    std::lock_guard<std::recursive_mutex> lock(payload_mutex);
    if (!status_cache.is_object()) {
        status_cache = nlohmann::json::object();
    }

    for (const auto& item : updates.items()) {
        if (item.value().is_object()) {
            nlohmann::json& target = status_cache[item.key()];
            if (!target.is_object()) {
                target = nlohmann::json::object();
            }
            for (const auto& field : item.value().items()) {
                target[field.key()] = field.value();
            }
        } else {
            status_cache[item.key()] = item.value();
        }
    }
}

nlohmann::json MoonrakerPrinterAgent::build_print_payload_locked() const
{
    nlohmann::json payload;
    payload["print"]["command"]            = "push_status";
    payload["print"]["msg"]                = 0;
    payload["print"]["support_mqtt_alive"] = true;

    std::string state = "IDLE";
    if (status_cache.contains("print_stats") && status_cache["print_stats"].contains("state") &&
        status_cache["print_stats"]["state"].is_string()) {
        state = map_moonraker_state(status_cache["print_stats"]["state"].get<std::string>());
    }
    payload["print"]["gcode_state"] = state;
    if (status_cache.contains("print_stats") && status_cache["print_stats"].contains("state") &&
        status_cache["print_stats"]["state"].is_string()) {
        payload["print"]["moonraker_print_state"] = status_cache["print_stats"]["state"].get<std::string>();
    }
    if (status_cache.contains("__klippy_state") && status_cache["__klippy_state"].is_string()) {
        payload["print"]["klippy_state"] = status_cache["__klippy_state"].get<std::string>();
    }
    if (status_cache.contains("idle_timeout") && status_cache["idle_timeout"].is_object() &&
        status_cache["idle_timeout"].contains("state") && status_cache["idle_timeout"]["state"].is_string()) {
        payload["print"]["idle_state"] = status_cache["idle_timeout"]["state"].get<std::string>();
    }

    // Map Moonraker state to Bambu stage numbers
    int mc_print_stage = 0;
    if (status_cache.contains("print_stats") && status_cache["print_stats"].contains("state")) {
        std::string mr_state = status_cache["print_stats"]["state"].get<std::string>();
        if (mr_state == "printing")
            mc_print_stage = 1;
        else if (mr_state == "paused")
            mc_print_stage = 2;
        else if (mr_state == "complete")
            mc_print_stage = 3;
        else if (mr_state == "error")
            mc_print_stage = 4;
    }
    payload["print"]["mc_print_stage"] = mc_print_stage;

    // Leave mc_print_error_code and print_error at 0
    // UI expects numeric HMS codes - setting to 1 shows generic error dialog
    // Only set if real mapping from Moonraker error strings to HMS codes is defined
    payload["print"]["mc_print_error_code"] = 0;
    payload["print"]["print_error"]         = 0;

    // Map homed axes to bit field: X=bit0, Y=bit1, Z=bit2
    // WARNING: Apart from the storage state below, this clears the support flags (bit 3+)
    // Bit 3 = 220V voltage, bit 4 = auto recovery, etc.
    // This is acceptable for Moonraker (no AMS, different feature set)
    // Every push sets the storage state twice, from "sdcard" and then from home_flag bits 8-9,
    // so both must report it or the send dialog blocks.
    const bool storage = has_storage.load();
    payload["print"]["sdcard"] = storage;
    int home_flag = (storage ? DevStorage::HAS_SDCARD_NORMAL : DevStorage::NO_SDCARD) << 8;
    if (status_cache.contains("toolhead") && status_cache["toolhead"].contains("homed_axes")) {
        std::string homed = status_cache["toolhead"]["homed_axes"].get<std::string>();
        boost::algorithm::to_upper(homed);
        if (homed.find('X') != std::string::npos)
            home_flag |= 1; // bit 0
        if (homed.find('Y') != std::string::npos)
            home_flag |= 2; // bit 1
        if (homed.find('Z') != std::string::npos)
            home_flag |= 4; // bit 2
    }
    payload["print"]["home_flag"] = home_flag;
    if (status_cache.contains("toolhead") && status_cache["toolhead"].is_object()) {
        const auto& toolhead = status_cache["toolhead"];
        if (toolhead.contains("homed_axes") && toolhead["homed_axes"].is_string()) {
            payload["print"]["homed_axes"] = toolhead["homed_axes"].get<std::string>();
        }
        if (toolhead.contains("extruder") && toolhead["extruder"].is_string()) {
            const std::string extruder_name = toolhead["extruder"].get<std::string>();
            int active = -1;
            if (extruder_name == "extruder" || extruder_name == "extruder0") {
                active = 0;
            } else if (extruder_name.rfind("extruder", 0) == 0 && extruder_name.size() > 8) {
                try {
                    active = std::stoi(extruder_name.substr(8));
                } catch (...) {
                    active = -1;
                }
            }
            if (active >= 0 && active < 4)
                payload["print"]["active_extruder"] = active;
        }
    }

    // Moonraker doesn't provide temperature ranges via API - use hardcoded defaults
    payload["print"]["nozzle_temp_range"] = {100, 370}; // Typical Klipper range
    payload["print"]["bed_temp_range"]    = {0, 120};   // Typical bed range

    payload["print"]["support_send_to_sd"] = true;
    // Detect bed_leveling support from available objects (bed_mesh or probe)
    // Default to 0 (not supported) if neither object exists
    bool has_bed_leveling                    = (available_objects.count("bed_mesh") != 0 || available_objects.count("probe") != 0);
    payload["print"]["support_bed_leveling"] = has_bed_leveling ? 1 : 0;

    std::string light_mode;
    if (status_cache.contains("__chamber_light") && status_cache["__chamber_light"].contains("mode") &&
        status_cache["__chamber_light"]["mode"].is_string()) {
        light_mode = status_cache["__chamber_light"]["mode"].get<std::string>();
    } else {
        const std::string light_pin = moonraker_light_pin_name(available_objects);
        for (const std::string& light_object : { "output_pin " + light_pin, "pwm_tool " + light_pin }) {
            if (!light_pin.empty() && status_cache.contains(light_object) && status_cache[light_object].contains("value") &&
                status_cache[light_object]["value"].is_number()) {
                light_mode = moonraker_light_mode_from_value(status_cache[light_object]["value"].get<double>());
                break;
            }
        }
    }
    if (!light_mode.empty()) {
        payload["print"]["lights_report"] = nlohmann::json::array(
            { { { "node", "chamber_light" }, { "mode", light_mode } } });
    }

    if (status_cache.contains("__camera_streams") && status_cache["__camera_streams"].is_array() &&
        !status_cache["__camera_streams"].empty()) {
        payload["print"]["ipcam"]["ipcam_dev"] = "1";
        payload["print"]["ipcam"]["streams"] = status_cache["__camera_streams"];
        const auto& first_stream = status_cache["__camera_streams"].front();
        if (first_stream.is_object()) {
            if (first_stream.contains("stream_url") && first_stream["stream_url"].is_string())
                payload["print"]["ipcam"]["stream_url"] = first_stream["stream_url"];
            if (first_stream.contains("snapshot_url") && first_stream["snapshot_url"].is_string())
                payload["print"]["ipcam"]["snapshot_url"] = first_stream["snapshot_url"];
        }
    }

    const nlohmann::json* extruder = nullptr;
    if (status_cache.contains("extruder") && status_cache["extruder"].is_object()) {
        extruder = &status_cache["extruder"];
    } else {
        for (const auto& item : status_cache.items()) {
            if (item.value().is_object() && item.key().rfind("extruder", 0) == 0) {
                extruder = &item.value();
                break;
            }
        }
    }

    if (extruder) {
        if (extruder->contains("temperature") && (*extruder)["temperature"].is_number()) {
            payload["print"]["nozzle_temper"] = (*extruder)["temperature"].get<float>();
        }
        if (extruder->contains("target") && (*extruder)["target"].is_number()) {
            payload["print"]["nozzle_target_temper"] = (*extruder)["target"].get<float>();
        }
    }

    // Collect all extruder temperatures and per-tool fan speeds for multi-extruder support (e.g. Quadro with 4 tools)
    {
        nlohmann::json extruder_temps = nlohmann::json::array();
        for (int i = 0; i < 4; ++i) {
            const std::string ext_key = (i == 0) ? "extruder" : "extruder" + std::to_string(i);
            if (status_cache.contains(ext_key) && status_cache[ext_key].is_object()) {
                const auto& ext = status_cache[ext_key];
                nlohmann::json entry;
                entry["cur"] = ext.value("temperature", 0.0f);
                entry["tgt"] = ext.value("target", 0.0f);

                // Per-tool cooling fan: fan_generic fan_t0, fan_t1, fan_t2, fan_t3
                const std::string fan_key = "fan_generic fan_t" + std::to_string(i);
                if (status_cache.contains(fan_key) && status_cache[fan_key].is_object()) {
                    const auto& fg = status_cache[fan_key];
                    entry["fan"] = fg.value("speed", -1.0f);
                } else {
                    entry["fan"] = -1.0f; // no per-tool fan data
                }
                extruder_temps.push_back(entry);
            }
        }
        if (extruder_temps.size() > 1) {
            payload["print"]["nozzle_tempers"] = extruder_temps;
        }
    }

    if (status_cache.contains("heater_bed") && status_cache["heater_bed"].is_object()) {
        const auto& bed = status_cache["heater_bed"];
        if (bed.contains("temperature") && bed["temperature"].is_number()) {
            payload["print"]["bed_temper"] = bed["temperature"].get<float>();
        }
        if (bed.contains("target") && bed["target"].is_number()) {
            payload["print"]["bed_target_temper"] = bed["target"].get<float>();
        }
    }

    // Handle fan speed - only if Moonraker provides "fan" object (standard API)
    if (status_cache.contains("fan") && status_cache["fan"].is_object() && !status_cache["fan"].empty()) {
        const auto& fan = status_cache["fan"];
        if (fan.contains("speed") && fan["speed"].is_number()) {
            double speed = fan["speed"].get<double>();
            int    pwm   = 0;
            if (speed <= 1.0) {
                pwm = static_cast<int>(speed * 255.0 + 0.5);
            } else {
                pwm = static_cast<int>(speed + 0.5);
            }
            pwm                          = std::clamp(pwm, 0, 255);
            payload["print"]["fan_gear"] = pwm;
        } else if (fan.contains("power") && fan["power"].is_number()) {
            double power                 = fan["power"].get<double>();
            int    pwm                   = static_cast<int>(power * 255.0 + 0.5);
            pwm                          = std::clamp(pwm, 0, 255);
            payload["print"]["fan_gear"] = pwm;
        }
    }
    // If "fan" object doesn't exist, don't include fan_gear in payload

    if (status_cache.contains("print_stats") && status_cache["print_stats"].contains("filename") &&
        status_cache["print_stats"]["filename"].is_string()) {
        payload["print"]["subtask_name"] = status_cache["print_stats"]["filename"].get<std::string>();
    }

    if (status_cache.contains("print_stats") && status_cache["print_stats"].contains("filename")) {
        payload["print"]["gcode_file"] = status_cache["print_stats"]["filename"];
    }

    int mc_percent = -1;
    if (status_cache.contains("virtual_sdcard") && status_cache["virtual_sdcard"].contains("progress") &&
        status_cache["virtual_sdcard"]["progress"].is_number()) {
        const double progress = status_cache["virtual_sdcard"]["progress"].get<double>();
        if (progress >= 0.0) {
            mc_percent = std::clamp(static_cast<int>(progress * 100.0 + 0.5), 0, 100);
        }
    }
    if (mc_percent < 0 && status_cache.contains("display_status") && status_cache["display_status"].is_object()) {
        const auto& ds = status_cache["display_status"];
        if (ds.contains("progress") && ds["progress"].is_number()) {
            const double progress = ds["progress"].get<double>();
            if (progress >= 0.0) {
                mc_percent = std::clamp(static_cast<int>(progress * 100.0 + 0.5), 0, 100);
            }
        }
    }
    if (mc_percent >= 0) {
        payload["print"]["mc_percent"] = mc_percent;
    }

    int current_layer = -1;
    int total_layer = -1;

    // Layer counts from Klipper SET_PRINT_STATS_INFO (slicer macros), mapped to Bambu-style fields
    if (status_cache.contains("print_stats") && status_cache["print_stats"].is_object()) {
        const auto& ps = status_cache["print_stats"];
        if (ps.contains("info") && ps["info"].is_object()) {
            const auto& info = ps["info"];
            double value = 0.0;
            if (json_number_value(info, {"current_layer", "current_layer_num", "layer", "layer_num"}, value))
                current_layer = std::max(0, static_cast<int>(value));
            if (json_number_value(info, {"total_layer", "total_layers", "total_layer_num", "layer_count", "layers"}, value))
                total_layer = std::max(0, static_cast<int>(value));
        }
    }

    // Populate thumbnail URL and estimated_time from file metadata (fetched async on filename change)
    if (status_cache.contains("__file_metadata")) {
        const auto& meta = status_cache["__file_metadata"];

        // Thumbnail: pick the largest available thumbnail
        if (meta.contains("thumbnails") && meta["thumbnails"].is_array()) {
            std::string best_path;
            int         best_pixels = 0;
            for (const auto& thumb : meta["thumbnails"]) {
                if (!thumb.is_object()) continue;
                const int pixels = thumb.value("width", 0) * thumb.value("height", 0);
                if (pixels > best_pixels) {
                    best_pixels = pixels;
                    best_path   = thumb.value("relative_path", "");
                }
            }
            if (!best_path.empty()) {
                // Thumbnails are served via Moonraker's file API (port 7125)
                payload["print"]["slice_info_thumbnail_url"] =
                    join_url(device_info.base_url, "/server/files/gcodes/" + best_path);
            }
        }

        // Estimated time from slicer metadata → use for remaining time and prediction
        double layer_count = 0.0;
        if (total_layer <= 0 && json_number_value(meta, {"layer_count", "layers", "total_layer", "total_layers", "total_layers_count", "layers_count"}, layer_count))
            total_layer = std::max(0, static_cast<int>(layer_count));

        double layer_height = 0.0;
        double first_layer_height = 0.0;
        double object_height = 0.0;
        json_number_value(meta, {"layer_height"}, layer_height);
        json_number_value(meta, {"first_layer_height", "first_layer_extr_height"}, first_layer_height);
        // Fallback: if layer_height not in metadata but first_layer_height is, use it as approximation
        if (layer_height <= 0.0 && first_layer_height > 0.0)
            layer_height = first_layer_height;
        if (total_layer <= 0 && json_number_value(meta, {"object_height", "max_z"}, object_height) && layer_height > 0.0) {
            const double first_height = first_layer_height > 0.0 ? first_layer_height : layer_height;
            total_layer = std::max(1, static_cast<int>(std::ceil((object_height - first_height) / layer_height)) + 1);
        }
        if (current_layer <= 0 && layer_height > 0.0) {
            double z = 0.0;
            if (moonraker_current_z(status_cache, z) && z > 0.0) {
                const double first_height = first_layer_height > 0.0 ? first_layer_height : layer_height;
                current_layer = z <= first_height ? 1 : static_cast<int>(std::floor((z - first_height) / layer_height)) + 2;
                if (total_layer > 0)
                    current_layer = std::min(current_layer, total_layer);
            }
        }

        if (meta.contains("estimated_time") && meta["estimated_time"].is_number()) {
            const int estimated_seconds = static_cast<int>(meta["estimated_time"].get<double>());
            if (estimated_seconds > 0)
                payload["print"]["slice_info_prediction"] = estimated_seconds;
        }
    }

    if (current_layer >= 0)
        payload["print"]["layer_num"] = current_layer;
    if (total_layer > 0)
        payload["print"]["total_layer_num"] = total_layer;

    // Remaining = slicer estimated_time - Moonraker print_duration. No local clock:
    // restarting the app must not reset the countdown.
    int slicer_estimated = 0;
    if (payload.contains("print") && payload["print"].contains("slice_info_prediction") &&
        payload["print"]["slice_info_prediction"].is_number())
        slicer_estimated = payload["print"]["slice_info_prediction"].get<int>();

    double print_duration = 0.0;
    if (status_cache.contains("print_stats") && status_cache["print_stats"].is_object() &&
        status_cache["print_stats"].contains("print_duration") &&
        status_cache["print_stats"]["print_duration"].is_number())
        print_duration = status_cache["print_stats"]["print_duration"].get<double>();

    payload["print"]["print_duration"] = print_duration;
    if (status_cache.contains("print_stats") && status_cache["print_stats"].is_object() &&
        status_cache["print_stats"].contains("filament_used") &&
        status_cache["print_stats"]["filament_used"].is_number()) {
        payload["print"]["filament_used"] = status_cache["print_stats"]["filament_used"].get<double>();
    }
    if (status_cache.contains("virtual_sdcard") && status_cache["virtual_sdcard"].is_object()) {
        const auto& vsd = status_cache["virtual_sdcard"];
        if (vsd.contains("progress") && vsd["progress"].is_number())
            payload["print"]["virtual_progress"] = vsd["progress"].get<double>();
        if (vsd.contains("file_position") && vsd["file_position"].is_number())
            payload["print"]["file_position"] = vsd["file_position"].get<double>();
    }

    if (slicer_estimated > 0) {
        const int remaining_seconds = std::max(0, slicer_estimated - static_cast<int>(std::round(std::max(0.0, print_duration))));
        payload["print"]["mc_remaining_time"] = remaining_seconds / 60;
    } else if (mc_percent > 0 && mc_percent < 100 && print_duration > 0.0) {
        const double estimated_total   = print_duration * 100.0 / mc_percent;
        const int    remaining_seconds = std::max(0, static_cast<int>(estimated_total - print_duration));
        payload["print"]["mc_remaining_time"] = remaining_seconds / 60;
    }

    const auto now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    payload["t_utc"] = now_ms;

    return payload;
}

void MoonrakerPrinterAgent::dispatch_message(const std::string& dev_id, const std::string& payload)
{
    OnMessageFn   local_fn;
    OnMessageFn   cloud_fn;
    QueueOnMainFn queue_fn;
    {
        std::lock_guard<std::recursive_mutex> lock(state_mutex);
        local_fn = on_local_message_fn;
        cloud_fn = on_message_fn;
        queue_fn = queue_on_main_fn;
    }

    if (!local_fn && !cloud_fn) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: dispatch_message - no message callback registered!";
        return;
    }

    auto dispatch = [dev_id, payload, local_fn, cloud_fn]() {
        if (local_fn) {
            local_fn(dev_id, payload);
            return;
        }
        if (cloud_fn) {
            cloud_fn(dev_id, payload);
        }
    };

    if (queue_fn) {
        queue_fn(dispatch);
    } else {
        dispatch();
    }
}

bool MoonrakerPrinterAgent::release_idle_print_file(const std::string& base_url, const std::string& api_key) const
{
    if (base_url.empty())
        return false;

    nlohmann::json status;
    std::string    error;
    if (!query_printer_status(base_url, api_key, status, error, {})) {
        BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: pre-upload status query failed: " << error;
        return false;
    }

    std::string state;
    if (status.contains("print_stats") && status["print_stats"].is_object() &&
        status["print_stats"].contains("state") && status["print_stats"]["state"].is_string()) {
        state = status["print_stats"]["state"].get<std::string>();
        boost::algorithm::to_lower(state);
    }
    if (state == "printing" || state == "paused")
        return false;

    nlohmann::json payload;
    payload["script"] = "SDCARD_RESET_FILE";
    const std::string payload_str = payload.dump();

    bool ok = false;
    auto http = Http::post(join_url(base_url, "/printer/gcode/script"));
    if (!api_key.empty())
        http.header("X-Api-Key", api_key);
    http.header("Content-Type", "application/json")
        .set_post_body(payload_str)
        .timeout_connect(5)
        .timeout_max(15)
        .on_complete([&](std::string, unsigned status_code) {
            ok = status_code >= 200 && status_code < 300;
        })
        .on_error([&](std::string body, std::string err, unsigned status_code) {
            BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: SDCARD_RESET_FILE failed: " << err
                                       << " HTTP " << status_code << " body=" << body;
        })
        .perform_sync();

    if (ok)
        BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: released idle print file (state=" << state << ")";
    return ok;
}

bool MoonrakerPrinterAgent::upload_gcode(const std::string& local_path,
                                         const std::string& filename,
                                         const std::string& base_url,
                                         const std::string& api_key,
                                         OnUpdateStatusFn   update_fn,
                                         WasCancelledFn     cancel_fn)
{
    namespace fs = boost::filesystem;

    // Validate file exists
    fs::path source_path(local_path);
    if (!fs::exists(source_path)) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: File does not exist: " << local_path;
        return false;
    }

    // Check file size
    std::uintmax_t file_size = fs::file_size(source_path);
    if (file_size > 1024 * 1024 * 1024) { // 1GB limit
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: File too large: " << file_size << " bytes";
        return false;
    }

    // Sanitize filename to prevent path traversal attacks
    std::string safe_filename = sanitize_filename(filename);

    auto try_upload = [&](int attempt) {
        bool        result = true;
        std::string http_error;
        unsigned    http_status = 0;
        std::string http_body;

        auto http = Http::post(join_url(base_url, "/server/files/upload"));
        if (!api_key.empty()) {
            http.header("X-Api-Key", api_key);
        }
        http.form_add("root", "gcodes")
            .form_add("print", "false")
            .form_add_file("file", source_path.string(), safe_filename)
            .timeout_connect(15)
            .timeout_max(300)
            .on_complete([&](std::string body, unsigned status) {
                http_status = status;
                http_body   = std::move(body);
                if (status < 200 || status >= 300) {
                    result     = false;
                    http_error = "HTTP " + std::to_string(status);
                }
            })
            .on_error([&](std::string body, std::string err, unsigned status) {
                http_status = status;
                http_body   = std::move(body);
                http_error  = err;
                if (status > 0)
                    http_error += " (HTTP " + std::to_string(status) + ")";
                result = false;
            })
            .on_progress([&](Http::Progress progress, bool& cancel) {
                if (cancel_fn && cancel_fn()) {
                    cancel = true;
                    result = false;
                    return;
                }
                if (update_fn && progress.ultotal > 0) {
                    int percent = static_cast<int>((progress.ulnow * 100) / progress.ultotal);
                    update_fn(PrintingStageUpload, percent, _u8L("Uploading..."));
                }
            })
            .perform_sync();

        if (!result) {
            BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: Upload failed attempt=" << attempt
                                     << " error=" << http_error << " HTTP " << http_status
                                     << " body=" << http_body;
        }
        return result;
    };

    if (try_upload(1))
        return true;

    // First attempt often dies on a reserved previous job or a brief Moonraker stall
    // after a long-lived slicer session. Release again and retry once.
    release_idle_print_file(base_url, api_key);
    std::this_thread::sleep_for(std::chrono::milliseconds(750));
    if (cancel_fn && cancel_fn())
        return false;
    return try_upload(2);
}

int MoonrakerPrinterAgent::pause_print(const std::string& dev_id)
{
    send_gcode_async(dev_id, "PAUSE");
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::resume_print(const std::string& dev_id)
{
    send_gcode_async(dev_id, "RESUME");
    return BAMBU_NETWORK_SUCCESS;
}

int MoonrakerPrinterAgent::cancel_print(const std::string& dev_id)
{
    send_gcode_async(dev_id, "CANCEL_PRINT");
    return BAMBU_NETWORK_SUCCESS;
}

bool MoonrakerPrinterAgent::start_printer_print(const std::string& filename) const
{
    if (filename.empty() || device_info.base_url.empty()) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: printer/print/start missing filename or URL";
        return false;
    }

    nlohmann::json payload;
    payload["filename"] = filename;
    const std::string payload_str = payload.dump();
    const std::string url         = join_url(device_info.base_url, "/printer/print/start");

    bool        success = false;
    std::string http_error;

    auto http = Http::post(url);
    if (!device_info.api_key.empty()) {
        http.header("X-Api-Key", device_info.api_key);
    }
    http.header("Content-Type", "application/json")
        .set_post_body(payload_str)
        .timeout_connect(5)
        .timeout_max(15)
        .on_complete([&](std::string body, unsigned status) {
            (void) body;
            if (status == 200) {
                success = true;
            } else {
                http_error = "HTTP error: " + std::to_string(status);
            }
        })
        .on_error([&](std::string body, std::string err, unsigned status) {
            (void) body;
            http_error = err;
            if (status > 0)
                http_error += " (HTTP " + std::to_string(status) + ")";
        })
        .perform_sync();

    if (!success) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: printer/print/start failed: " << http_error;
        return false;
    }

    BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: printer.print.start filename=" << filename;
    return true;
}

bool MoonrakerPrinterAgent::send_jsonrpc_command(const std::string&    base_url,
                                                 const std::string&    api_key,
                                                 const nlohmann::json& request,
                                                 std::string&          response) const
{
    std::string request_str = request.dump();
    std::string url         = join_url(base_url, "/printer/print/start");

    bool        success = false;
    std::string http_error;

    auto http = Http::post(url);
    if (!api_key.empty()) {
        http.header("X-Api-Key", api_key);
    }
    http.header("Content-Type", "application/json")
        .set_post_body(request_str)
        .timeout_connect(5)
        // Some firmware, like Qidi's, copies the file before starting the print and only answers afterwards
        .timeout_max(60)
        .on_complete([&](std::string body, unsigned status) {
            if (status == 200) {
                response = body;
                success  = true;
            } else {
                http_error = "HTTP " + std::to_string(status);
            }
        })
        .on_error([&](std::string body, std::string err, unsigned status) { http_error = err; })
        .perform_sync();

    if (!success) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: JSON-RPC command failed: " << http_error;
    }

    return success;
}

void MoonrakerPrinterAgent::enqueue_websocket_message(std::string message)
{
    std::lock_guard<std::mutex> lock(ws_outbound_mutex);
    ws_outbound.push_back(std::move(message));
}

bool MoonrakerPrinterAgent::request_over_websocket(const std::string& method,
                                                   const nlohmann::json& params,
                                                   nlohmann::json& result_out,
                                                   std::string& error,
                                                   int timeout_ms)
{
    if (!ws_connected.load()) {
        error = "WebSocket not connected";
        return false;
    }

    const int id = next_jsonrpc_id.fetch_add(1);
    auto pending = std::make_shared<PendingWsRpc>();
    {
        std::lock_guard<std::mutex> lock(pending_ws_rpc_mutex);
        pending_ws_rpcs[id] = pending;
    }

    nlohmann::json request;
    request["jsonrpc"] = "2.0";
    request["method"]  = method;
    request["params"]  = params.is_null() ? nlohmann::json::object() : params;
    request["id"]      = id;
    enqueue_websocket_message(request.dump());

    std::unique_lock<std::mutex> lock(pending->mutex);
    const bool completed = pending->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
        return pending->done;
    });
    if (!completed) {
        {
            std::lock_guard<std::mutex> map_lock(pending_ws_rpc_mutex);
            pending_ws_rpcs.erase(id);
        }
        error = "WebSocket RPC timeout";
        return false;
    }
    if (!pending->ok) {
        error = pending->error.empty() ? "WebSocket RPC failed" : pending->error;
        return false;
    }

    result_out = std::move(pending->result);
    return true;
}

bool MoonrakerPrinterAgent::list_gcode_files(nlohmann::json& files_out, std::string& error, int timeout_ms)
{
    nlohmann::json params;
    params["root"] = "gcodes";
    nlohmann::json result;
    if (!request_over_websocket("server.files.list", params, result, error, timeout_ms))
        return false;
    if (!result.is_array()) {
        error = "Unexpected server.files.list result";
        return false;
    }
    files_out = std::move(result);
    return true;
}

bool MoonrakerPrinterAgent::fetch_gcode_metadata(const std::string& filename,
                                                 nlohmann::json& metadata_out,
                                                 std::string& error,
                                                 int timeout_ms)
{
    if (filename.empty()) {
        error = "Missing filename";
        return false;
    }
    nlohmann::json params;
    params["filename"] = filename;
    nlohmann::json result;
    if (!request_over_websocket("server.files.metadata", params, result, error, timeout_ms))
        return false;
    if (!result.is_object()) {
        error = "Unexpected server.files.metadata result";
        return false;
    }
    metadata_out = std::move(result);
    return true;
}

void MoonrakerPrinterAgent::perform_connection_async(const std::string& dev_id, const std::string& base_url, const std::string& api_key, uint64_t generation)
{
    const std::shared_ptr<ConnectLifetime> life = connect_lifetime;
    auto is_stale = [life, generation]() {
        return !life->alive.load() || generation != life->generation.load();
    };

    int         result = BAMBU_NETWORK_ERR_CONNECTION_TO_PRINTER_FAILED;
    std::string error_msg;

    // Early exit if a newer connection was started before we begin
    if (is_stale()) {
        return;
    }

    try {
        // Nothing else retries the connection, so retry with the status stream's backoff until superseded: the printer
        // may still be starting, and on macOS the first attempt has been seen refused while the app's Local Network
        // access is checked
        MoonrakerDeviceInfo fetched_info;
        for (int attempt = 0; !fetch_device_info(base_url, api_key, fetched_info, error_msg, is_stale); ++attempt) {
            if (is_stale()) {
                return;
            }
            const auto delay = ws_timings.reconnect_delay * (1 << std::min(attempt, 5));
            BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: Failed to fetch server info: " << error_msg << ", retrying in "
                                       << delay.count() << "ms";
            // Short steps, so a disconnect or the destructor does not wait out the delay
            const auto step = std::chrono::milliseconds(50);
            for (auto waited = std::chrono::milliseconds(0); waited < delay && !is_stale(); waited += step) {
                std::this_thread::sleep_for(step);
            }
            if (is_stale()) {
                return;
            }
        }

        // Commit fetched info back to device_info under lock, only if still current
        {
            std::lock_guard<std::recursive_mutex> lock(connect_mutex);
            if (is_stale()) {
                return;
            }
            device_info.dev_name     = fetched_info.dev_name.empty() ? dev_id : fetched_info.dev_name;
            if (!fetched_info.model_name.empty())
                device_info.model_name = fetched_info.model_name;
            device_info.identity_confirmed = fetched_info.identity_confirmed;
            if (fetched_info.identity_confirmed && !fetched_info.model_id.empty())
                device_info.model_id = fetched_info.model_id;
            device_info.version      = fetched_info.version;
            device_info.klippy_state = fetched_info.klippy_state;
        }

// Orca todo: disable websocket for now, as we don't use MonitorPanel for Moonraker printers yet
#if 1
        // Query initial status
        nlohmann::json initial_status;
        if (query_printer_status(base_url, api_key, initial_status, error_msg, is_stale)) {
            // Under connect_mutex, so a superseded connection never writes into the next connection's cache
            std::lock_guard<std::recursive_mutex> lock(connect_mutex);
            if (is_stale()) {
                return;
            }
            update_status_cache(initial_status);
            BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: Initial status queried successfully";
        } else if (!is_stale()) {
            BOOST_LOG_TRIVIAL(warning) << "MoonrakerPrinterAgent: Initial status query failed: " << error_msg;
        }
        // A cancelled status query must end the connection attempt. Camera discovery
        // is a separate HTTP request and would otherwise wait out its own timeout.
        if (is_stale()) {
            return;
        }

        nlohmann::json camera_streams;
        if (fetch_camera_streams(base_url, api_key, camera_streams, error_msg)) {
            if (is_stale()) {
                return;
            }
            {
                std::lock_guard<std::recursive_mutex> lock(payload_mutex);
                status_cache["__camera_streams"] = camera_streams;
            }
            BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: Camera streams discovered: " << camera_streams.size();
        } else {
            BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: Camera discovery unavailable: " << error_msg;
        }

        join_stopped_status_stream();
        {
            std::lock_guard<std::recursive_mutex> lock(connect_mutex);
            if (is_stale()) {
                return;
            }
            start_status_stream(dev_id, base_url, api_key);
        }
#endif

        // Success!
        result = BAMBU_NETWORK_SUCCESS;

    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "MoonrakerPrinterAgent: Connection exception: " << e.what();
        error_msg = std::string("exception: ") + e.what();
        result    = BAMBU_NETWORK_ERR_CONNECTION_TO_PRINTER_FAILED;
    }

    if (result == BAMBU_NETWORK_SUCCESS) {
        if (!is_stale())
            announce_printhost_device();
        std::lock_guard<std::recursive_mutex> lock(connect_mutex);
        if (!is_stale()) {
            dispatch_local_connect(ConnectStatusOk, dev_id, "0");
            dispatch_printer_connected(dev_id);
            BOOST_LOG_TRIVIAL(info) << "MoonrakerPrinterAgent: connect_printer completed - dev_id=" << dev_id;
        }
    } else if (result != BAMBU_NETWORK_ERR_CANCELED) {
        // Orca todo: revist here, for now don't send error, this is set current MachineObject to null
        // dispatch_local_connect(ConnectStatusFailed, dev_id, error_msg);
    }
}

bool MoonrakerPrinterAgent::is_numeric(const std::string& value)
{
    return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

std::string MoonrakerPrinterAgent::normalize_base_url(bool use_ssl, const std::string& host, const std::string& port)
{
    std::string value = use_ssl ? "https://" : "http://";
    value += host;
    value += port.empty() ? "" : (":" + port);
    return value;
}

std::string MoonrakerPrinterAgent::join_url(const std::string& base_url, const std::string& path) const
{
    if (base_url.empty()) {
        return "";
    }
    if (path.empty()) {
        return base_url;
    }
    if (base_url.back() == '/' && path.front() == '/') {
        return base_url.substr(0, base_url.size() - 1) + path;
    }
    if (base_url.back() != '/' && path.front() != '/') {
        return base_url + "/" + path;
    }
    return base_url + path;
}

// Sanitize filename to prevent path traversal attacks
// Extracts only the basename, removing any path components
std::string MoonrakerPrinterAgent::sanitize_filename(const std::string& filename)
{
    if (filename.empty()) {
        return "print.gcode";
    }
    // boost's Windows path parsing would also split at ':', which printer file names may contain
    const std::string basename = filename.substr(filename.find_last_of("/\\") + 1);
    if (basename.empty() || basename == "." || basename == "..") {
        return "print.gcode";
    }
    return basename;
}

} // namespace Slic3r
