#pragma once

#include <WebServer.h>

inline bool isDirectGateRequest(WebServer& server) {
  const String host = server.header("Host");
  const String ip = server.client().localIP().toString();
  if (ip == "0.0.0.0" || (host != ip && host != ip + ":80")) return false;
  const String origin = server.header("Origin");
  return origin.isEmpty() || origin == "http://" + ip || origin == "http://" + ip + ":80";
}

inline void registerGateApi(WebServer& server, const char* path, HTTPMethod method,
                            WebServer::THandlerFunction handler, WebServer::THandlerFunction upload = {}) {
  const auto guardedHandler = [&server, handler]() {
    if (isDirectGateRequest(server)) {
      handler();
    } else {
      server.send(403, "application/json", R"({"error":"Use the gate's direct IP and same-origin portal"})");
    }
  };
  if (upload) {
    // Arduino calls upload callbacks while parsing, before the route handler.
    server.on(path, method, guardedHandler, [&server, upload]() {
      if (isDirectGateRequest(server)) upload();
    });
  } else {
    server.on(path, method, guardedHandler);
  }
}
