#include "https_server.h"

#include "esp_log.h"
#include "esp_tls.h"
#include "lwip/sockets.h"

#include <fcntl.h>
#include <new>

// For struct sock_db, a connection inside ESP-IDF's web server. It is not public,
// so look here first after an ESP-IDF update.
#include "esp_httpd_priv.h"

namespace
{
constexpr char TAG[] = "https_server";

struct connection_t
{
  esp_tls_t *tls = nullptr; // made when the client first sends something
  bool ready = false;       // the handshake is complete
};

esp_tls_cfg_server_t tls_config = {};

void close_connection(void *context)
{
  connection_t *connection = static_cast<connection_t *>(context);
  if (connection->tls != nullptr) esp_tls_server_session_delete(connection->tls);
  delete connection;
}

esp_tls_t *tls_of(httpd_handle_t server, int socket)
{
  const connection_t *connection = static_cast<connection_t *>(httpd_sess_get_transport_ctx(server, socket));
  return connection != nullptr && connection->ready ? connection->tls : nullptr;
}

int receive(httpd_handle_t server, int socket, char *data, size_t length, int)
{
  esp_tls_t *tls = tls_of(server, socket);
  return tls == nullptr ? HTTPD_SOCK_ERR_FAIL : esp_tls_conn_read(tls, data, length);
}

int send_data(httpd_handle_t server, int socket, const char *data, size_t length, int)
{
  esp_tls_t *tls = tls_of(server, socket);
  return tls == nullptr ? HTTPD_SOCK_ERR_FAIL : esp_tls_conn_write(tls, data, length);
}

// Data that TLS has already decrypted, which select() cannot see.
int pending(httpd_handle_t server, int socket)
{
  esp_tls_t *tls = tls_of(server, socket);
  return tls == nullptr ? 0 : esp_tls_get_bytes_avail(tls);
}

bool set_blocking(int socket, bool blocking)
{
  const int flags = fcntl(socket, F_GETFL, 0);
  return flags >= 0 && fcntl(socket, F_SETFL, blocking ? flags & ~O_NONBLOCK : flags | O_NONBLOCK) == 0;
}

// A new connection costs a few bytes until its client says something.
esp_err_t open_connection(httpd_handle_t server, int socket)
{
  connection_t *connection = new (std::nothrow) connection_t;
  if (connection == nullptr) return ESP_ERR_NO_MEM;
  if (!set_blocking(socket, false))
  {
    delete connection;
    return ESP_FAIL;
  }
  httpd_sess_set_transport_ctx(server, socket, connection, close_connection);
  httpd_sess_set_recv_override(server, socket, receive);
  httpd_sess_set_send_override(server, socket, send_data);
  httpd_sess_set_pending_override(server, socket, pending);
  return ESP_OK;
}

// Goes as far with the handshake as the data that has arrived allows.
esp_err_t continue_handshake(connection_t &connection, httpd_handle_t server, int socket)
{
  if (connection.tls == nullptr)
  {
    connection.tls = esp_tls_init();
    if (connection.tls == nullptr) return ESP_ERR_NO_MEM;
    if (esp_tls_server_session_init(&tls_config, socket, connection.tls) != ESP_OK) return ESP_FAIL;
  }
  const int result = esp_tls_server_session_continue_async(connection.tls);
  if (result == ESP_TLS_ERR_SSL_WANT_READ) return ESP_OK; // the client's turn: serve the others
  // Our side of a handshake is 1 to 2 KB and always fits the empty send buffer
  // of a new connection. A client for which it does not is not worth waiting for.
  if (result != 0) return ESP_FAIL;
  connection.ready = set_blocking(socket, true); // requests are read and answered as before
  if (!connection.ready) return ESP_FAIL;
  // Now a client that speaks TLS: the last to go when places run out.
  httpd_sess_update_lru_counter(server, socket);
  return ESP_OK;
}
}

// The web server calls httpd_sess_process() for each connection that has data, to
// read and answer one request. The linker option --wrap (main/CMakeLists.txt)
// sends those calls here first; the original is then called __real_...
// An error closes the connection.
extern "C" esp_err_t __real_httpd_sess_process(struct httpd_data *server, struct sock_db *session);
extern "C" esp_err_t __wrap_httpd_sess_process(struct httpd_data *server, struct sock_db *session)
{
  if (session->free_transport_ctx == close_connection) // not one of the plain-HTTP LAN port
  {
    connection_t &connection = *static_cast<connection_t *>(session->transport_ctx);
    if (!connection.ready) return continue_handshake(connection, server, session->fd);
  }
  return __real_httpd_sess_process(server, session);
}

esp_err_t https_server_start(httpd_handle_t *server, httpd_config_t config, const unsigned char *certificate,
                             size_t certificate_length, const unsigned char *private_key,
                             size_t private_key_length)
{
  tls_config.servercert_buf = certificate;
  tls_config.servercert_bytes = certificate_length;
  tls_config.serverkey_buf = private_key;
  tls_config.serverkey_bytes = private_key_length;
  config.open_fn = open_connection;
  const esp_err_t result = httpd_start(server, &config);
  if (result == ESP_OK) ESP_LOGI(TAG, "Listening on port %u", config.server_port);
  return result;
}
