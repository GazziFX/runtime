# The configuration of workerd, the runtime of Cloudflare Workers, for a published application. It is written next to
# the published files as "workerd.capnp": "workerd serve workerd.capnp" runs it on 127.0.0.1:8787.
# See docs/using-nativeaot/workers.md.
using Workerd = import "/workerd/workerd.capnp";

const config :Workerd.Config = (
  services = [
    (name = "main", worker = .worker),
    (name = "internet", network = (allow = ["public", "private", "local"])),
  ],
  sockets = [ (name = "http", address = "127.0.0.1:8787", http = (), service = "main") ],
);

const worker :Workerd.Worker = (
  modules = [
    (name = "@@ENTRY@@", esModule = embed "@@ENTRY@@"),
    (name = "dotnet.workers.js", esModule = embed "dotnet.workers.js"),
    (name = "dotnet.js", esModule = embed "dotnet.js"),
    (name = "dotnet.native.js", esModule = embed "dotnet.native.js"),
    (name = "dotnet.runtime.js", esModule = embed "dotnet.runtime.js"),
    (name = "dotnet.native.wasm", wasm = embed "dotnet.native.wasm"),
  ],
  compatibilityDate = "@@DATE@@",
  globalOutbound = "internet",
);
