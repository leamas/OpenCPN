/**************************************************************************
 *   Copyright (C) 2022 David Register                                     *
 *   Copyright (C) 2022-2023  Alec Leamas                                  *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, see <https://www.gnu.org/licenses/>. *
 **************************************************************************/

/**
 *  \file
 *
 *  Implement rest_server.h -- REST API server
 */

#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <wx/app.h>
#include <wx/dialog.h>
#include <wx/event.h>
#include <wx/filename.h>
#include <wx/log.h>
#include <wx/string.h>

#include "config.h"

#include "microhttpd.h"
#include "observable/event.h"

#include "model/config_vars.h"
#include "model/comm_navmsg_bus.h"
#include "model/gui_events.h"
#include "model/logger.h"
#include "model/navobj_db.h"
#include "model/nav_object_database.h"
#include "model/ocpn_utils.h"
#include "model/pincode.h"
#include "model/rest_server.h"

/** Event from IO thread to main */
wxDEFINE_EVENT(REST_IO_EVT, ObservedEvt);

using namespace std::chrono_literals;

static const char* const kHttpsAddr = "http://0.0.0.0:8443";

static const char* const kHttpsPortableAddr = "http://0.0.0.0:8444";
static const char* const kVersionReply = R"--({ "version": "@version@" })--";
static const char* const kListRoutesReply =
    R"--( { "version": "@version@", "routes": "@routes@" })--";

/** Kind of messages sent from io thread to main code. */
enum { ORS_START_OF_SESSION, ORS_CHUNK_N, ORS_CHUNK_LAST };

struct RestIoEvtData {
  const enum class Cmd {
    Ping,
    Object,
    CheckWrite,
    ListRoutes,
    ActivateRoute,
    ReverseRoute,
    PluginMsg,
  } cmd;

  const std::string api_key;  ///< Rest API parameter apikey
  const std::string source;   ///< Rest API parameter source
  const std::string id;       ///< rest API parameter id for PluginMsg.
  const bool force;           ///< rest API parameter force
  const bool activate;        ///< rest API parameter activate

  /** GPX data for Cmd::Object, Guid for Cmd::CheckWrite, Activate, Reverse. */
  const std::string payload;

  /** Create a Cmd::Object instance. */
  static RestIoEvtData CreateCmdData(const std::string& key,
                                     const std::string& src,
                                     const std::string& gpx_data, bool _force,
                                     bool _activate) {
    return {Cmd::Object, key, src, gpx_data, "", _force, _activate};
  }

  /** Create a Cmd::Ping instance: */
  static RestIoEvtData CreatePingData(const std::string& key,
                                      const std::string& src) {
    return {Cmd::Ping, key, src, "", ""};
  }

  /** Create a Cmd::CheckWrite instance. */
  static RestIoEvtData CreateChkWriteData(const std::string& key,
                                          const std::string& src,
                                          const std::string& guid) {
    return {Cmd::CheckWrite, key, src, "", guid};
  }

  /** Create a Cmd::ListRoutes instance. */
  static RestIoEvtData CreateListRoutesData(const std::string& key,
                                            const std::string& src) {
    return {Cmd::ListRoutes, key, src, "", ""};
  }

  static RestIoEvtData CreateActivateRouteData(const std::string& key,
                                               const std::string& src,
                                               const std::string& guid) {
    return {Cmd::ActivateRoute, key, src, guid, ""};
  }

  static RestIoEvtData CreatePluginMsgData(const std::string& key,
                                           const std::string& src,
                                           const std::string& id,
                                           const std::string& msg) {
    return {Cmd::PluginMsg, key, src, msg, id};
  }

  static RestIoEvtData CreateReverseRouteData(const std::string& key,
                                              const std::string& src,
                                              const std::string& guid) {
    return {Cmd::ReverseRoute, key, src, guid, ""};
  }

private:
  RestIoEvtData(Cmd c, std::string key, std::string src, std::string _payload,
                std::string _id, bool _force, bool _activate);
  RestIoEvtData(Cmd c, std::string key, std::string src, std::string _payload,
                std::string id)
      : RestIoEvtData(c, std::move(key), std::move(src), std::move(_payload),
                      std::move(id), false, false) {}
};

static void PostEvent(RestServer* parent,
                      const std::shared_ptr<RestIoEvtData>& evt_data, int id) {
  auto evt = new ObservedEvt(REST_IO_EVT, id);
  evt->SetSharedPtr(evt_data);
  parent->QueueEvent(evt);
  if (!dynamic_cast<wxApp*>(wxAppConsole::GetInstance())) {
    wxTheApp->ProcessPendingEvents();
  }
}

std::string RestResultText(RestServerResult result) {
  wxString s;
  switch (result) {
    case RestServerResult::NoError:
      s = _("No error");
    case RestServerResult::GenericError:
      s = _("Server Generic Error");
    case RestServerResult::ObjectRejected:
      s = _("Peer rejected object");
    case RestServerResult::DuplicateRejected:
      s = _("Peer rejected duplicate object");
    case RestServerResult::RouteInsertError:
      s = _("Peer internal error (insert)");
    case RestServerResult::NewPinRequested:
      s = _("Peer requests new pincode");
    case RestServerResult::ObjectParseError:
      s = _("XML parse error");
    case RestServerResult::Void:
      s = _("Unspecified error");
  }
  return s.ToStdString();
}

//========================================================================

static std::string HttpVarToString(struct MHD_Connection* connection,
                                   const char* var) {
  const char* value =
      MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, var);
  return value ? value : "";
}

static MHD_Result DoQueueMessage(MHD_Connection* conn, int code, char* msg) {

  MHD_Response* response =
      MHD_create_response_from_buffer(strlen(msg), msg, MHD_RESPMEM_PERSISTENT);
  MHD_Result ret = MHD_queue_response(conn, code, response);
  MHD_destroy_response(response);
  return ret;
}

/** Send an arbitrary status message */
static MHD_Result QueueMessage(MHD_Connection* conn, int code, const char* fmt,
                               ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  return DoQueueMessage(conn, code, buf);
}

/** Send a 200  status message */
static MHD_Result QueueMessage(MHD_Connection* conn, const char* fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  return DoQueueMessage(conn, MHD_HTTP_OK, buf);
}

static MHD_Result HandleRxObject(MHD_Connection* connection,
                                 RestServer* rest_server, void** req_cls,
                                 const void* upload_data,
                                 size_t& upload_data_size) {

  assert(rest_server && "Null parent pointer");
  if (!*req_cls) {
    *req_cls = new std::string();
    std::string xml_content = *static_cast<std::string*>(*req_cls);
    auto data_ptr = std::make_shared<RestIoEvtData>(
        RestIoEvtData::CreateCmdData("", "", xml_content, false, false));
    PostEvent(rest_server, data_ptr, ORS_START_OF_SESSION);
    return MHD_YES;
  }
  if (upload_data_size) {
    auto* data = static_cast<std::string*>(*req_cls);
    data->append(static_cast<const char*>(upload_data), upload_data_size);
    upload_data_size = 0;
    return MHD_YES;
  }
  rest_server->UpdateReturnStatus(RestServerResult::Void);
  std::string source = HttpVarToString(connection, "source");
  if (!source.empty()) {
    std::string api_key = HttpVarToString(connection, "apikey");
    std::string force = HttpVarToString(connection, "force");
    std::string activate = HttpVarToString(connection, "activate");
    std::string xml_content = *static_cast<std::string*>(*req_cls);
    auto data_ptr = std::make_shared<RestIoEvtData>(
        RestIoEvtData::CreateCmdData("", "", xml_content, false, false));
    PostEvent(rest_server, data_ptr, ORS_CHUNK_N);
    data_ptr = std::make_shared<RestIoEvtData>(RestIoEvtData::CreateCmdData(
        api_key, source, "", !force.empty(), !activate.empty()));
    rest_server->UpdateReturnStatus(RestServerResult::Void);
    PostEvent(rest_server, data_ptr, ORS_CHUNK_LAST);
    std::unique_lock<std::mutex> lock{rest_server->ret_mutex};
    bool r = rest_server->return_status_cv.wait_for(lock, 10s, [&] {
      return rest_server->GetReturnStatus() != RestServerResult::Void;
    });
    if (!r) wxLogWarning("Timeout waiting for REST server condition");
    QueueMessage(connection, "{\"result\": %d}\n",
                 rest_server->GetReturnStatus());
  }
  delete static_cast<std::string*>(*req_cls);
  *req_cls = nullptr;
  return MHD_YES;
}

static MHD_Result HandleReverseRoute(MHD_Connection* connection,
                                     RestServer* parent) {
  std::string apikey = HttpVarToString(connection, "apikey");
  std::string source = HttpVarToString(connection, "source");
  std::string guid = HttpVarToString(connection, "guid");
  if (!source.empty()) {
    assert(parent && "Null parent pointer");
    parent->UpdateReturnStatus(RestServerResult::Void);
    auto data_ptr = std::make_shared<RestIoEvtData>(
        RestIoEvtData::CreateReverseRouteData(apikey, source, guid));
    PostEvent(parent, data_ptr, ORS_CHUNK_LAST);
    std::unique_lock<std::mutex> lock{parent->ret_mutex};
    bool r = parent->return_status_cv.wait_for(lock, 10s, [&] {
      return parent->GetReturnStatus() != RestServerResult::Void;
    });
    if (!r) wxLogWarning("Timeout waiting for REST server condition");
  }
  return QueueMessage(connection, "{\"result\": %d}\n",
                      parent->GetReturnStatus());
}

static MHD_Result HandlePing(MHD_Connection* connection, RestServer* parent) {
  std::string api_key = HttpVarToString(connection, "apikey");
  std::string source = HttpVarToString(connection, "source");
  if (!source.empty()) {
    assert(parent && "Null parent pointer");
    parent->UpdateReturnStatus(RestServerResult::Void);
    auto data_ptr = std::make_shared<RestIoEvtData>(
        RestIoEvtData::CreatePingData(api_key, source));
    PostEvent(parent, data_ptr, ORS_CHUNK_LAST);
    std::unique_lock<std::mutex> lock{parent->ret_mutex};
    bool r = parent->return_status_cv.wait_for(lock, 10s, [&] {
      return parent->GetReturnStatus() != RestServerResult::Void;
    });
    if (!r) wxLogWarning("Timeout waiting for REST server condition");
  }
  return QueueMessage(connection, "{\"result\": %d, \"version\": \"%s\"}\n",
                      static_cast<int>(parent->GetReturnStatus()),
                      VERSION_FULL);
}

static MHD_Result HandleWritable(MHD_Connection* connection,
                                 RestServer* parent) {
  std::string apikey = HttpVarToString(connection, "apikey");
  std::string source = HttpVarToString(connection, "source");
  std::string guid = HttpVarToString(connection, "guid");
  if (!source.empty()) {
    assert(parent && "Null parent pointer");
    parent->UpdateReturnStatus(RestServerResult::Void);
    auto data_ptr = std::make_shared<RestIoEvtData>(
        RestIoEvtData::CreateChkWriteData(apikey, source, guid));
    PostEvent(parent, data_ptr, ORS_CHUNK_LAST);
    std::unique_lock<std::mutex> lock{parent->ret_mutex};
    bool r = parent->return_status_cv.wait_for(lock, 10s, [&] {
      return parent->GetReturnStatus() != RestServerResult::Void;
    });
    if (!r) wxLogWarning("Timeout waiting for REST server condition");
  }
  return QueueMessage(connection, "{\"result\": %d}\n",
                      parent->GetReturnStatus());
}
static MHD_Result HandleListRoutes(MHD_Connection* connection,
                                   RestServer* parent) {
  std::string apikey = HttpVarToString(connection, "apikey");
  std::string source = HttpVarToString(connection, "source");
  if (!source.empty()) {
    assert(parent && "Null parent pointer");
    parent->UpdateReturnStatus(RestServerResult::Void);
    auto data_ptr = std::make_shared<RestIoEvtData>(
        RestIoEvtData::CreateListRoutesData(apikey, source));
    PostEvent(parent, data_ptr, ORS_CHUNK_LAST);
    std::unique_lock<std::mutex> lock{parent->ret_mutex};
    bool r = parent->return_status_cv.wait_for(lock, 10s, [&] {
      return parent->GetReturnStatus() != RestServerResult::Void;
    });
    if (!r) wxLogWarning("Timeout waiting for REST server condition");
  }
  return QueueMessage(connection, parent->m_reply_body.c_str());
}

static MHD_Result HandleActivateRoute(MHD_Connection* connection,
                                      RestServer* parent) {
  std::string apikey = HttpVarToString(connection, "apikey");
  std::string source = HttpVarToString(connection, "source");
  std::string guid = HttpVarToString(connection, "guid");
  if (!source.empty()) {
    assert(parent && "Null parent pointer");
    parent->UpdateReturnStatus(RestServerResult::Void);
    auto data_ptr = std::make_shared<RestIoEvtData>(
        RestIoEvtData::CreateActivateRouteData(apikey, source, guid));
    PostEvent(parent, data_ptr, ORS_CHUNK_LAST);
    std::unique_lock<std::mutex> lock{parent->ret_mutex};
    bool r = parent->return_status_cv.wait_for(lock, 10s, [&] {
      return parent->GetReturnStatus() != RestServerResult::Void;
    });
    if (!r) wxLogWarning("Timeout waiting for REST server condition");
  }
  return QueueMessage(connection, "{\"result\": %d}\n",
                      parent->GetReturnStatus());
}
static MHD_Result HandlePluginMsg(MHD_Connection* connection,
                                  RestServer* rest_server, void** req_cls,
                                  const void* upload_data,
                                  size_t& upload_size) {

  assert(rest_server && "Null parent pointer");
  if (!*req_cls) {
    *req_cls = new std::string();
    auto data_ptr = std::make_shared<RestIoEvtData>(
        RestIoEvtData::CreatePluginMsgData("", "", "", ""));
    PostEvent(rest_server, data_ptr, ORS_START_OF_SESSION);
    return MHD_YES;
  }
  if (upload_size) {
    auto* data = static_cast<std::string*>(*req_cls);
    data->append(static_cast<const char*>(upload_data), upload_size);
    upload_size = 0;
    return MHD_YES;
  }
  std::string source = HttpVarToString(connection, "source");
  if (!source.empty()) {
    std::string apikey = HttpVarToString(connection, "apikey");
    std::string id = HttpVarToString(connection, "id");
    std::string message = HttpVarToString(connection, "message");
    auto* data = static_cast<std::string*>(*req_cls);  // FIXME internal error
    auto data_ptr = std::make_shared<RestIoEvtData>(
        RestIoEvtData::CreatePluginMsgData("", "", "", *data));
    PostEvent(rest_server, data_ptr, ORS_CHUNK_N);
    data_ptr = std::make_shared<RestIoEvtData>(
        RestIoEvtData::CreatePluginMsgData(apikey, source, id, ""));
    rest_server->UpdateReturnStatus(RestServerResult::Void);
    PostEvent(rest_server, data_ptr, ORS_CHUNK_LAST);
    std::unique_lock<std::mutex> lock{rest_server->ret_mutex};
    bool r = rest_server->return_status_cv.wait_for(lock, 10s, [&] {
      return rest_server->GetReturnStatus() != RestServerResult::Void;
    });
    if (!r) wxLogWarning("Timeout waiting for REST server condition");
    QueueMessage(connection, "{\"result\": %d}\n",
                 rest_server->GetReturnStatus());
  }
  delete static_cast<std::string*>(*req_cls);
  *req_cls = nullptr;
  return MHD_YES;
}

enum MHD_Result AnswerToConnection(void* cls, struct MHD_Connection* connection,
                                   const char* url, const char* method,
                                   const char* /* version */,
                                   const char* upload_data,
                                   size_t* upload_data_size, void** req_cls) {
  auto* rest_server = static_cast<RestServer*>(cls);
  std::string uc_method(method);
  std::transform(uc_method.begin(), uc_method.end(), uc_method.begin(),
                 ::toupper);

  const std::string kGet = "GET";
  const std::string kPost = "POST";
  if (std::string("/api/ping") == url && uc_method == kGet)
    return HandlePing(connection, rest_server);
  if (std::string("/api/writable") == url && uc_method == kGet)
    return HandleWritable(connection, rest_server);
  if (std::string("/api/get-version") == url && uc_method == kGet) {
    std::string reply(kVersionReply);
    ocpn::replace(reply, "@version@", PACKAGE_VERSION);
    return QueueMessage(connection, reply.c_str());
  }
  if (std::string("/api/reverse-route") == url && uc_method == kGet)
    return HandleReverseRoute(connection, rest_server);
  if (std::string("/api/list-routes") == url && uc_method == kGet)
    return HandleListRoutes(connection, rest_server);
  if (std::string("/api/activate-route") == url && uc_method == kGet)
    return HandleActivateRoute(connection, rest_server);
  if (std::string("/api/plugin-msg") == url && uc_method == kPost) {
    return HandlePluginMsg(connection, rest_server, req_cls, upload_data,
                           *upload_data_size);
  }
  if (std::string("/api/rx_object") == url && uc_method == kPost) {
    return HandleRxObject(connection, rest_server, req_cls, upload_data,
                          *upload_data_size);
  }
  QueueMessage(connection, MHD_HTTP_NOT_FOUND,
               "<html><body> Unknown  method %s on endpoint: %s </body></html>",
               method, url);
  return MHD_YES;
};

RestServer::IoThread::IoThread(RestServer& parent, std::string ip)
    : m_run_flag(-1),
      m_parent(parent),
      m_server_ip(std::move(ip)),
      m_daemon(nullptr) {}

void RestServer::IoThread::Run() {
  m_run_flag = 1;

  // Create HTTPS listener
  MESSAGE_LOG << "Listening on " << m_server_ip << "\n";

  int port = -1;
  size_t colon_pos = m_server_ip.rfind(':');
  std::string port_string(m_server_ip.substr(colon_pos + 1));
  try {
    port = std::stoi(port_string);
  } catch (std::logic_error&) {
  }
  if (port != -1) {
    m_daemon = MHD_start_daemon(  // clang-format off
        MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_SSL, port,
        nullptr, nullptr,
        &AnswerToConnection, &m_parent,
        MHD_OPTION_HTTPS_MEM_KEY, m_parent.m_key.c_str(),
        MHD_OPTION_HTTPS_MEM_CERT, m_parent.m_cert.c_str(),
        MHD_OPTION_END);  // clang-format on
  }
  if (!m_daemon) std::cerr << "Cannot start httpd daemon\n";  // FIXME (leamas)
}

void RestServer::IoThread::Stop() {
  MHD_stop_daemon(m_daemon);
  m_run_flag = -1;
}

bool RestServer::IoThread::WaitUntilStopped() {
  assert(m_run_flag == -1 && "Attempt to WaitUntilStopped() without Stop()");
  return true;
}

RestServer::Apikeys RestServer::Apikeys::Parse(const std::string& s) {
  Apikeys apikeys;
  auto ip_keys = ocpn::split(s.c_str(), ";");
  for (const auto& ip_key : ip_keys) {
    auto words = ocpn::split(ip_key.c_str(), ":");
    if (words.size() != 2) continue;
    if (apikeys.find(words[0]) == apikeys.end()) {
      apikeys[words[0]] = words[1];
    }
  }
  return apikeys;
}

std::string RestServer::Apikeys::ToString() const {
  std::stringstream ss;
  for (const auto& it : *this) ss << it.first << ":" << it.second << ";";
  return ss.str();
}

void RestServer::UpdateReturnStatus(RestServerResult result) {
  {
    std::lock_guard<std::mutex> lock{ret_mutex};
    return_status = result;
  }
  return_status_cv.notify_one();
}

RestServer::RestServer(RestServerDlgCtx ctx, RouteCtx route_ctx, bool& portable)
    : m_endpoint(portable ? kHttpsPortableAddr : kHttpsAddr),
      m_dlg_ctx(std::move(ctx)),
      m_route_ctx(std::move(route_ctx)),
      return_status(RestServerResult::Void),
      m_pin_dialog(nullptr),
      m_overwrite(false),
      m_io_thread(*this, m_endpoint),
      m_pincode(Pincode::Create()) {
  // Prepare the wxEventHandler to accept events from the io thread
  Bind(REST_IO_EVT, &RestServer::HandleServerMessage, this);
}

RestServer::~RestServer() { StopServer(); }
bool RestServer::StartServer(const fs::path& certificate_location) {
  m_certificate_directory = certificate_location.string();
  auto cert_file = (certificate_location / "cert.pem");
  auto key_file = (certificate_location / "key.pem");

  std::stringstream ss;
  std::ifstream cert(cert_file);
  ss << cert.rdbuf();
  m_cert = ss.str();
  ss.clear();
  std::ifstream key(key_file);
  ss << key.rdbuf();
  m_key = ss.str();

  // Load persistent config info and  kick off the  Server thread
  LoadConfig();
  if (!m_std_thread.joinable()) {
    m_std_thread = std::thread([&]() { m_io_thread.Run(); });
  }
  return true;
}

void RestServer::StopServer() {
  wxLogDebug("Stopping REST service");
  //  Kill off the IO Thread if alive
  if (m_std_thread.joinable()) {
    wxLogDebug("Stopping io thread");
    m_io_thread.Stop();
    m_io_thread.WaitUntilStopped();
    m_std_thread.join();
  }
}

bool RestServer::LoadConfig() {
  TheBaseConfig()->SetPath("/Settings/RestServer");
  wxString key_string;
  TheBaseConfig()->Read("ServerKeys", &key_string);
  m_key_map = Apikeys::Parse(key_string.ToStdString());
  TheBaseConfig()->Read("ServerOverwriteDuplicates", &m_overwrite, false);
  return true;
}

bool RestServer::SaveConfig() {
  TheBaseConfig()->SetPath("/Settings/RestServer");
  TheBaseConfig()->Write("ServerKeys", wxString(m_key_map.ToString()));
  TheBaseConfig()->Write("ServerOverwriteDuplicates", m_overwrite);
  TheBaseConfig()->Flush();
  return true;
}

bool RestServer::CheckApiKey(const RestIoEvtData& evt_data) {
  // Look up the api key in the hash map. If found, we are done.
  if (m_key_map.find(evt_data.source) != m_key_map.end()) {
    if (m_key_map[evt_data.source] == evt_data.api_key) return true;
  }
  // Need a new PIN confirmation, add it to map and persist
  m_pincode = Pincode::Create();
  std::string new_api_key = m_pincode.Hash();
  if (evt_data.api_key.size() < 10)  // client sends old-style keys
    new_api_key = m_pincode.CompatHash();

  m_key_map[evt_data.source] = new_api_key;
  SaveConfig();

  std::stringstream ss;
  ss << evt_data.source << " " << _("wants to send you new data.") << "\n"
     << _("Please enter the following PIN number on ") << evt_data.source << " "
     << _("to pair with this device") << "\n";
  if (m_pin_dialog) m_pin_dialog->Destroy();
  m_pin_dialog = m_dlg_ctx.run_pincode_dlg(ss.str(), m_pincode.ToString());

  return false;
}

void RestServer::HandleServerMessage(ObservedEvt& event) {
  auto evt_data = obs::UnpackEvtPointer<RestIoEvtData>(event);
  m_reply_body = "";
  switch (event.GetId()) {
    case ORS_START_OF_SESSION:
      // Prepare a temp file to catch chunks that might follow
      m_upload_path = wxFileName::CreateTempFileName("ocpn_tul").ToStdString();

      m_ul_stream.open(m_upload_path.c_str(), std::ios::out | std::ios::trunc);
      if (!m_ul_stream.is_open()) {
        wxLogMessage("REST_server: Cannot open %s for write", m_upload_path);
        m_upload_path.clear();  // reset for next time.
        return;
      }
      return;
    case ORS_CHUNK_N:
      //  Stream out to temp file
      if (!m_upload_path.empty() && m_ul_stream.is_open()) {
        m_ul_stream.write(
            evt_data->payload.c_str(),
            static_cast<std::streamsize>(evt_data->payload.size()));
      }
      return;
    case ORS_CHUNK_LAST:
      // Cancel existing dialog and close temp file
      if (m_pin_dialog) wxQueueEvent(m_pin_dialog, new wxCloseEvent);
      if (!m_upload_path.empty() && m_ul_stream.is_open()) m_ul_stream.close();
      break;
    default:
      return;
  }

  if (!CheckApiKey(*evt_data)) {
    UpdateReturnStatus(RestServerResult::NewPinRequested);
    return;
  }

  switch (evt_data->cmd) {
    case RestIoEvtData::Cmd::Ping:
      UpdateReturnStatus(RestServerResult::NoError);
      return;
    case RestIoEvtData::Cmd::CheckWrite: {
      auto guid = evt_data->payload;
      auto dup = m_route_ctx.find_route_by_guid(guid);
      if (!dup || evt_data->force || m_overwrite) {
        UpdateReturnStatus(RestServerResult::NoError);
      } else {
        UpdateReturnStatus(RestServerResult::DuplicateRejected);
      }
      return;
    }
    case RestIoEvtData::Cmd::Object: {
      pugi::xml_document doc;
      pugi::xml_parse_result result = doc.load_file(m_upload_path.c_str());
      if (result.status == pugi::status_ok) {
        m_upload_path.clear();  // empty for next time

        pugi::xml_node objects = doc.child("gpx");
        for (pugi::xml_node object = objects.first_child(); object;
             object = object.next_sibling()) {
          if (!strcmp(object.name(), "rte")) {
            HandleRoute(object, *evt_data);
          } else if (!strcmp(object.name(), "trk")) {
            HandleTrack(object, *evt_data);
          } else if (!strcmp(object.name(), "wpt")) {
            HandleWaypoint(object, *evt_data);
          }
        }
      } else {
        UpdateReturnStatus(RestServerResult::ObjectParseError);
      }
      break;
    }
    case RestIoEvtData::Cmd::ListRoutes: {
      std::stringstream ss;
      ss << "[";
      for (auto& r : *pRouteList) {
        if (ss.str() != "[") ss << ", ";
        ss << "[ \"" << r->GetGUID() << "\", \"" << r->GetName() << "\"]";
      }
      ss << "]";
      std::string reply(kListRoutesReply);
      ocpn::replace(reply, "@version@", PACKAGE_VERSION);
      ocpn::replace(reply, "@routes@", ss.str());
      m_reply_body = reply;
      UpdateReturnStatus(RestServerResult::NoError);
    } break;
    case RestIoEvtData::Cmd::ActivateRoute: {
      auto guid = evt_data->payload;
      activate_route.Notify(guid);
      UpdateReturnStatus(RestServerResult::NoError);
    } break;
    case RestIoEvtData::Cmd::ReverseRoute: {
      auto guid = evt_data->payload;
      if (guid.empty()) {
        UpdateReturnStatus(RestServerResult::ObjectRejected);
      } else {
        reverse_route.Notify(guid);
        UpdateReturnStatus(RestServerResult::NoError);
      }
    } break;
    case RestIoEvtData::Cmd::PluginMsg: {
      std::ifstream f(m_upload_path);
      m_upload_path.clear();  // empty for next time
      std::stringstream ss;
      ss << f.rdbuf();
      auto msg = std::make_shared<PluginMsg>(PluginMsg(evt_data->id, ss.str()));
      NavMsgBus::GetInstance().Notify(msg);
      UpdateReturnStatus(RestServerResult::NoError);
    } break;
  }
}

void RestServer::HandleRoute(pugi::xml_node object,
                             const RestIoEvtData& evt_data) {
  Route* route = GPXLoadRoute1(object, false, false, false, 0, true);
  // Check for duplicate GUID
  bool add = true;
  bool overwrite_one = false;
  Route* duplicate = m_route_ctx.find_route_by_guid(route->GetGUID());
  if (duplicate) {
    if (!m_overwrite && !evt_data.force) {
      auto result = m_dlg_ctx.run_accept_object_dlg(
          _("The received route already exists on this system.\nReplace?"),
          _("Always replace objects?"));
      if (result.status != ID_STG_OK) {
        add = false;
        UpdateReturnStatus(RestServerResult::DuplicateRejected);
      } else {
        m_overwrite = result.check1_value;
        overwrite_one = true;
        SaveConfig();
      }
    }
  }
  if (add) {
    if (m_overwrite || overwrite_one || evt_data.force) {
      //  Remove the existing duplicate route before adding new route
      m_route_ctx.delete_route(duplicate);  // Also handles the navobj.db delete
    }
    // Add the route to the global list
    NavObjectCollection1 pSet;
    if (InsertRouteA(route, &pSet)) {
      NavObj_dB::GetInstance().InsertRoute(route);
      UpdateReturnStatus(RestServerResult::NoError);
      if (evt_data.activate)
        activate_route.Notify(route->GetGUID().ToStdString());
      GuiEvents::GetInstance().on_routes_update.Notify();
    } else {
      UpdateReturnStatus(RestServerResult::RouteInsertError);
    }
  }
  UpdateRouteMgr();
}

void RestServer::HandleTrack(pugi::xml_node object,
                             const RestIoEvtData& evt_data) {
  Track* track = GPXLoadTrack1(object, true, false, false, 0);
  // Check for duplicate GUID
  bool add = true;
  bool overwrite_one = false;

  Track* duplicate = m_route_ctx.find_track_by_guid(track->m_GUID);
  if (duplicate) {
    if (!m_overwrite && !evt_data.force) {
      auto result = m_dlg_ctx.run_accept_object_dlg(
          _("The received track already exists on this system.\nReplace?"),
          _("Always replace objects?"));

      if (result.status != ID_STG_OK) {
        add = false;
        UpdateReturnStatus(RestServerResult::DuplicateRejected);
      } else {
        m_overwrite = result.check1_value;
        overwrite_one = true;
        SaveConfig();
      }
    }
  }
  if (add) {
    if (m_overwrite || overwrite_one || evt_data.force) {
      NavObj_dB::GetInstance().DeleteTrack(duplicate);
      m_route_ctx.delete_track(duplicate);
    }
    // Add the track to the global list
    if (InsertTrack(track, false)) {
      NavObj_dB::GetInstance().InsertTrack(track);
      UpdateReturnStatus(RestServerResult::NoError);
    } else
      UpdateReturnStatus(RestServerResult::RouteInsertError);
    m_dlg_ctx.top_level_refresh();
  }
}

void RestServer::HandleWaypoint(pugi::xml_node object,
                                const RestIoEvtData& evt_data) {
  RoutePoint* rp =
      GPXLoadWaypoint1(object, "circle", "", false, false, false, 0);
  rp->m_bIsolatedMark = true;  // This is an isolated mark
  // Check for duplicate GUID
  bool add = true;
  bool overwrite_one = false;

  RoutePoint* duplicate = m_route_ctx.find_wpt_by_guid(rp->m_GUID);
  if (duplicate) {
    if (!m_overwrite && !evt_data.force) {
      auto result = m_dlg_ctx.run_accept_object_dlg(
          _("The received waypoint already exists on this system.\nReplace?"),
          _("Always replace objects?"));
      if (result.status != ID_STG_OK) {
        add = false;
        UpdateReturnStatus(RestServerResult::DuplicateRejected);
      } else {
        m_overwrite = result.check1_value;
        overwrite_one = true;
        SaveConfig();
      }
    }
  }
  if (add) {
    if (m_overwrite || overwrite_one || evt_data.force) {
      NavObj_dB::GetInstance().DeleteRoutePoint(duplicate);
      m_route_ctx.delete_waypoint(duplicate);
    }
    if (InsertWpt(rp, m_overwrite || overwrite_one || evt_data.force)) {
      UpdateReturnStatus(RestServerResult::NoError);
      NavObj_dB::GetInstance().InsertRoutePoint(rp);
    } else
      UpdateReturnStatus(RestServerResult::RouteInsertError);
    m_dlg_ctx.top_level_refresh();
  }
}

RestIoEvtData::RestIoEvtData(Cmd c, std::string key, std::string src,
                             std::string _payload, std::string _id, bool _force,
                             bool _activate)
    : cmd(c),
      api_key(std::move(key)),
      source(std::move(src)),
      id(std::move(_id)),
      force(_force),
      activate(_activate),
      payload(std::move(_payload)) {}

RestServerDlgCtx::RestServerDlgCtx()
    : run_pincode_dlg([](const std::string&, const std::string&) -> wxDialog* {
        return nullptr;
      }),
      update_route_mgr([]() {}),
      run_accept_object_dlg([](const wxString&, const wxString&) {
        return AcceptObjectDlgResult();
      }),
      top_level_refresh([]() {}) {}

RouteCtx::RouteCtx()
    : find_route_by_guid(
          [](const wxString&) { return static_cast<Route*>(nullptr); }),
      find_track_by_guid(
          [](const wxString&) { return static_cast<Track*>(nullptr); }),
      find_wpt_by_guid(
          [](const wxString&) { return static_cast<RoutePoint*>(nullptr); }),
      delete_route([](Route*) -> void {}),
      delete_track([](Track*) -> void {}),
      delete_waypoint([](RoutePoint*) -> void {}) {}
