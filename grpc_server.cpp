// Native C++20 LocalAI gRPC backend directly embedding inferzero's Engine.
#include "src/full_speed.h"
#include "zero/engine.h"
#include "src/tokenizer.h"
#include "tools/sampler.h"

#include "backend.pb.h"
#include "backend.grpc.pb.h"

#include <grpcpp/grpcpp.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static std::unique_ptr<grpc::Server> g_server;

static void handle_signal(int) {
  if (g_server) {
    g_server->Shutdown();
  }
}

static fs::path executable_dir(const char* argv0) {
  std::error_code ec;
  fs::path p = fs::read_symlink("/proc/self/exe", ec);
  if (!ec && !p.empty()) return p.parent_path();
  if (argv0 && *argv0) return fs::absolute(argv0, ec).parent_path();
  return fs::current_path(ec);
}

static std::string build_prompt_from_request(const backend::PredictOptions& req) {
  if (req.messages_size() == 0) {
    return req.prompt();
  }
  // ChatML format (standard for Qwen3.5/3.6/3.8 and compatible models)
  std::string out;
  for (const auto& m : req.messages()) {
    out += "<|im_start|>";
    out += m.role();
    out += "\n";
    out += m.content();
    out += "<|im_end|>\n";
  }
  out += "<|im_start|>assistant\n";
  return out;
}

class InferZeroService final : public backend::Backend::Service {
 public:
  explicit InferZeroService(fs::path exe_dir) : exe_dir_(std::move(exe_dir)) {}

  grpc::Status Health(grpc::ServerContext*, const backend::HealthMessage*,
                      backend::Reply* reply) override {
    reply->set_message("OK");
    return grpc::Status::OK;
  }

  grpc::Status Free(grpc::ServerContext*, const backend::HealthMessage*,
                    backend::Result* result) override {
    std::lock_guard<std::mutex> lock(mu_);
    engine_.reset();
    vocab_.reset();
    stop_ids_.clear();
    result->set_success(true);
    result->set_message("Model unloaded");
    return grpc::Status::OK;
  }

  grpc::Status LoadModel(grpc::ServerContext*, const backend::ModelOptions* req,
                         backend::Result* result) override {
    std::lock_guard<std::mutex> lock(mu_);

    std::string model_path = !req->modelfile().empty() ? req->modelfile() : req->model();
    if (!model_path.empty() && !fs::path(model_path).is_absolute() && !req->modelpath().empty()) {
      fs::path candidate = fs::path(req->modelpath()) / model_path;
      if (fs::exists(candidate)) model_path = candidate.string();
    }
    if (model_path.empty()) {
      result->set_success(false);
      result->set_message("No model path provided in ModelOptions");
      return grpc::Status::OK;
    }

    // Apply per-model EnvVars
    for (const auto& kv : req->envvars()) {
      setenv(kv.first.c_str(), kv.second.c_str(), 1);
    }

    EngineOptions eo;
    if (req->contextsize() > 0 && req->autocontexttarget() == 0) {
      eo.ctx = req->contextsize();
    } else if (const char* env_ctx = std::getenv("INFERZERO_CTX")) {
      try {
        int parsed = std::stoi(env_ctx);
        if (parsed > 0) eo.ctx = parsed;
      } catch (...) {
        eo.ctx = 32768;
      }
    } else {
      eo.ctx = 32768;
    }

    if (req->nbatch() > 0 && !req->batchmanaged()) {
      eo.chunk = req->nbatch();
    }

    if (!req->draftmodel().empty()) {
      eo.mtp = true;
      eo.mtp_model = req->draftmodel();
    }

    // Locate bundled OpenCL kernels relative to binary
    fs::path bundled_kernels = exe_dir_.parent_path() / "zero" / "kernels";
    if (fs::is_directory(bundled_kernels)) {
      eo.kernel_dir = bundled_kernels.string();
    }

    // Parse simple per-model options (e.g. "--mtp", "--fast")
    for (const auto& opt : req->options()) {
      if (opt == "--mtp" || opt == "mtp") eo.mtp = true;
      if (opt == "--fast" || opt == "fast") eo.fn_precise = 0;
      if (opt == "--attn-f32") eo.attn_int8 = false;
    }

    std::fprintf(stderr, "[inferzero-grpc] Loading model: %s (ctx=%d, chunk=%d, kernels=%s)\n",
                 model_path.c_str(), eo.ctx, eo.chunk, eo.kernel_dir.c_str());

    try {
      engine_.reset();
      vocab_.reset();
      stop_ids_.clear();

      GgufFile g(model_path);
      vocab_ = std::make_unique<Vocab>(g);
      if (vocab_->eos >= 0) stop_ids_.insert(vocab_->eos);
      for (const char* tok : {"<|im_end|>", "<|endoftext|>", "<end_of_turn>"}) {
        int id = vocab_->token(tok);
        if (id >= 0) stop_ids_.insert(id);
      }

      engine_ = std::make_unique<Engine>(model_path, eo);
    } catch (const std::exception& e) {
      engine_.reset();
      vocab_.reset();
      result->set_success(false);
      result->set_message(std::string("Failed to load model: ") + e.what());
      return grpc::Status::OK;
    }

    result->set_success(true);
    result->set_message("Model loaded successfully");
    return grpc::Status::OK;
  }

  grpc::Status Predict(grpc::ServerContext* ctx, const backend::PredictOptions* req,
                       backend::Reply* reply) override {
    std::string full_content;
    std::string full_reasoning;
    int prompt_tokens = 0;
    int gen_tokens = 0;

    auto status = run_generation(
        ctx, *req,
        [&](const std::string& content, const std::string& reasoning) {
          full_content += content;
          full_reasoning += reasoning;
          return true;
        },
        prompt_tokens, gen_tokens);

    if (!status.ok()) return status;

    reply->set_message(full_content);
    reply->set_tokens(gen_tokens);
    reply->set_prompt_tokens(prompt_tokens);
    if (!full_content.empty() || !full_reasoning.empty()) {
      auto* delta = reply->add_chat_deltas();
      delta->set_content(full_content);
      delta->set_reasoning_content(full_reasoning);
    }
    return grpc::Status::OK;
  }

  grpc::Status PredictStream(grpc::ServerContext* ctx, const backend::PredictOptions* req,
                             grpc::ServerWriter<backend::Reply>* writer) override {
    int prompt_tokens = 0;
    int gen_tokens = 0;

    auto status = run_generation(
        ctx, *req,
        [&](const std::string& content, const std::string& reasoning) {
          if (content.empty() && reasoning.empty()) return true;
          backend::Reply chunk;
          chunk.set_message(content);
          auto* delta = chunk.add_chat_deltas();
          delta->set_content(content);
          delta->set_reasoning_content(reasoning);
          return writer->Write(chunk);
        },
        prompt_tokens, gen_tokens);

    if (!status.ok()) return status;

    // Final usage summary chunk
    backend::Reply final_chunk;
    final_chunk.set_tokens(gen_tokens);
    final_chunk.set_prompt_tokens(prompt_tokens);
    writer->Write(final_chunk);
    return grpc::Status::OK;
  }

  grpc::Status TokenizeString(grpc::ServerContext*, const backend::PredictOptions* req,
                              backend::TokenizationResponse* resp) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (!vocab_) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "No model is loaded");
    }
    auto ids = vocab_->encode(req->prompt());
    resp->set_length(static_cast<int32_t>(ids.size()));
    for (int id : ids) resp->add_tokens(id);
    return grpc::Status::OK;
  }

  grpc::Status Detokenize(grpc::ServerContext*, const backend::DetokenizeRequest* req,
                          backend::DetokenizeResponse* resp) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (!vocab_) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "No model is loaded");
    }
    std::vector<int> ids(req->tokens().begin(), req->tokens().end());
    resp->set_content(vocab_->decode(ids));
    return grpc::Status::OK;
  }

 private:
  template <typename EmitFn>
  grpc::Status run_generation(grpc::ServerContext* ctx, const backend::PredictOptions& req,
                              EmitFn&& emit, int& out_prompt_tokens, int& out_gen_tokens) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!engine_ || !vocab_) {
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "No model is loaded");
    }

    const std::string prompt = build_prompt_from_request(req);
    std::vector<int> prompt_ids = vocab_->encode(prompt);
    if (vocab_->bos >= 0 && (prompt_ids.empty() || prompt_ids[0] != vocab_->bos)) {
      prompt_ids.insert(prompt_ids.begin(), vocab_->bos);
    }
    if (prompt_ids.empty()) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "Empty prompt");
    }

    out_prompt_tokens = static_cast<int>(prompt_ids.size());
    out_gen_tokens = 0;

    SamplingParams sp;
    if (req.temperature() > 0.0f) sp.temperature = req.temperature();
    if (req.topp() > 0.0f) sp.top_p = req.topp();
    if (req.topk() > 0) sp.top_k = req.topk();
    if (req.penalty() > 0.0f) sp.repeat_penalty = req.penalty();
    if (req.presencepenalty() != 0.0f) sp.presence_penalty = req.presencepenalty();
    if (req.frequencypenalty() != 0.0f) sp.frequency_penalty = req.frequencypenalty();
    if (req.seed() >= 0) {
      sp.has_seed = true;
      sp.seed = static_cast<uint64_t>(req.seed());
    }
    Sampler sampler(sp);

    const int max_tokens = req.tokens() > 0 ? req.tokens() : 2048;
    std::vector<std::string> stop_prompts(req.stopprompts().begin(), req.stopprompts().end());

    try {
      engine_->reset();
      const std::vector<float>* logits =
          &engine_->forward(prompt_ids.data(), static_cast<int>(prompt_ids.size()));

      std::vector<int> recent = prompt_ids;
      std::string acc_text;
      bool in_think = false;

      for (int step = 0; step < max_tokens; ++step) {
        if (ctx && ctx->IsCancelled()) break;

        int next_tok = sampler.sample(*logits, recent);
        if (stop_ids_.count(next_tok)) break;

        recent.push_back(next_tok);
        out_gen_tokens++;

        std::string piece = vocab_->piece(next_tok);
        acc_text += piece;

        // Check string stop prompts
        bool hit_stop = false;
        for (const auto& s : stop_prompts) {
          if (!s.empty() && acc_text.size() >= s.size() &&
              acc_text.compare(acc_text.size() - s.size(), s.size(), s) == 0) {
            hit_stop = true;
            break;
          }
        }
        if (hit_stop) break;

        // Split <think>...</think> into reasoning_content vs content
        if (piece == "<think>") {
          in_think = true;
        } else if (piece == "</think>") {
          in_think = false;
        } else if (!piece.empty()) {
          bool ok = in_think ? emit(std::string(), piece) : emit(piece, std::string());
          if (!ok) break;
        }

        if (step + 1 < max_tokens) {
          logits = &engine_->forward(&next_tok, 1);
        }
      }
    } catch (const std::exception& e) {
      return grpc::Status(grpc::StatusCode::INTERNAL,
                          std::string("inferzero generation error: ") + e.what());
    }

    return grpc::Status::OK;
  }

  fs::path exe_dir_;
  std::mutex mu_;
  std::unique_ptr<Vocab> vocab_;
  std::unique_ptr<Engine> engine_;
  std::set<int> stop_ids_;
};

int main(int argc, char** argv) {
  std::string addr = "localhost:50051";
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string(argv[i]) == "--addr") {
      addr = argv[i + 1];
      ++i;
    }
  }

  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);

  InferZeroService service(executable_dir(argc > 0 ? argv[0] : nullptr));

  grpc::ServerBuilder builder;
  builder.SetMaxReceiveMessageSize(50 * 1024 * 1024);
  builder.SetMaxSendMessageSize(50 * 1024 * 1024);
  builder.AddListeningPort(addr, grpc::InsecureServerCredentials());
  builder.RegisterService(&service);

  g_server = builder.BuildAndStart();
  if (!g_server) {
    std::fprintf(stderr, "[inferzero-grpc] Failed to bind gRPC server on %s\n", addr.c_str());
    return 1;
  }

  std::fprintf(stderr, "[inferzero-grpc] Listening on %s\n", addr.c_str());
  g_server->Wait();
  return 0;
}
