// A Node addon that gives WebAssembly.compileStreaming V8's code cache, the way a
// browser does: V8's embedder API for streaming compilation with cached bytes
// (v8::WasmStreaming) and for serializing a compiled module.
//
//   const cache = require('./v8cache.node');
//   cache.install();   // WebAssembly.compileStreaming({ wire, cache?, url? }) from now on
//   const source = { wire: bytes, cache: bytesFromAnEarlierRun };
//   const module = await WebAssembly.compileStreaming(source);   // source.used: the cache was taken
//   const bytes = cache.serialize(module);                      // ArrayBuffer, or undefined
#include <node.h>
#include <v8-wasm.h>

#include <cstring>
#include <vector>

namespace {
using namespace v8;

std::vector<uint8_t> Bytes(Local<Value> value) {
  Local<Uint8Array> array = value.As<Uint8Array>();
  std::vector<uint8_t> bytes(array->ByteLength());
  array->CopyContents(bytes.data(), bytes.size());
  return bytes;
}

void Streaming(const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();
  Local<Context> context = isolate->GetCurrentContext();
  std::shared_ptr<WasmStreaming> streaming = WasmStreaming::Unpack(isolate, args.Data());
  auto key = [&](const char* name) { return String::NewFromUtf8(isolate, name).ToLocalChecked(); };
  Local<Object> source;
  Local<Value> wire, cache, url;
  if (args.Length() < 1 || !args[0]->IsObject() || !args[0]->ToObject(context).ToLocal(&source) ||
      !source->Get(context, key("wire")).ToLocal(&wire) || !wire->IsUint8Array() ||
      !source->Get(context, key("cache")).ToLocal(&cache) || !source->Get(context, key("url")).ToLocal(&url)) {
    streaming->Abort(Exception::TypeError(key("compileStreaming({ wire: Uint8Array, cache?: Uint8Array, url?: string })")));
    return;
  }
  if (url->IsString()) {
    String::Utf8Value text(isolate, url);
    streaming->SetUrl(*text, text.length());
  }
  const bool cached = cache->IsUint8Array();
  if (cached) streaming->SetHasCompiledModuleBytes();
  const std::vector<uint8_t> wire_bytes = Bytes(wire);
  streaming->OnBytesReceived(wire_bytes.data(), wire_bytes.size());
  if (!cached) {
    streaming->Finish(WasmStreaming::ModuleCachingCallback{});
    return;
  }
  const std::vector<uint8_t> cache_bytes = Bytes(cache);
  bool used = false;
  streaming->Finish([&](WasmStreaming::ModuleCachingInterface& caching) {
    used = caching.SetCachedCompiledModuleBytes({cache_bytes.data(), cache_bytes.size()});
  });
  source->Set(context, key("used"), Boolean::New(isolate, used)).Check();
}

void Install(const FunctionCallbackInfo<Value>& args) {
  args.GetIsolate()->SetWasmStreamingCallback(Streaming);
}

void Serialize(const FunctionCallbackInfo<Value>& args) {
  if (args.Length() < 1 || !args[0]->IsWasmModuleObject()) return;
  OwnedBuffer buffer = args[0].As<WasmModuleObject>()->GetCompiledModule().Serialize();
  if (!buffer.size) return;
  Local<ArrayBuffer> result = ArrayBuffer::New(args.GetIsolate(), buffer.size);
  std::memcpy(result->Data(), buffer.buffer.get(), buffer.size);
  args.GetReturnValue().Set(result);
}
}  // namespace

NODE_MODULE_INIT() {
  NODE_SET_METHOD(exports, "install", Install);
  NODE_SET_METHOD(exports, "serialize", Serialize);
}
