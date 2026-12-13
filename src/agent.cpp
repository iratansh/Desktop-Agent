#include "agent.h"

#include <algorithm>
#include <iostream>
#include <stdexcept>

#include "prompts.h"
#include "tools.h"

namespace da {

namespace {

// One runaway turn can't flood the plan with calls.
constexpr std::size_t kMaxCallsPerTurn = 50;
constexpr std::size_t kLogWidth = 300;

std::string clip(std::string s) {
  if (s.size() > kLogWidth) s = s.substr(0, kLogWidth) + "...";
  return s;
}

std::string string_field(const json &o, const char *key) {
  auto it = o.find(key);
  return it != o.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::string trim_end(std::string s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  return s;
}

// Why the model gave us nothing to work with.
[[noreturn]] void fail_no_content(const json &response, const json *candidate) {
  std::string why;
  if (candidate) why = "finishReason: " + (string_field(*candidate, "finishReason").empty()
                                               ? std::string("unknown")
                                               : string_field(*candidate, "finishReason"));
  if (auto pf = response.find("promptFeedback"); pf != response.end() && pf->is_object()) {
    const std::string reason = string_field(*pf, "blockReason");
    if (!reason.empty()) why = "the request was blocked (" + reason + ")";
  }
  if (why.empty()) why = "no candidates in the response";
  throw std::runtime_error("the model returned no content; " + why);
}

} // namespace

Agent::Agent(VertexClient &llm, Plan &plan, AgentOptions opts)
    : llm_(llm), plan_(plan), opts_(opts) {}

AgentResult Agent::run(const std::string &goal) {
  AgentResult result;

  json contents = json::array();
  contents.push_back({{"role", "user"}, {"parts", json::array({{{"text", goal}}})}});

  const json base = {
      {"systemInstruction", {{"parts", json::array({{{"text", kSystemPrompt}}})}}},
      {"tools", json::array({{{"functionDeclarations", tool_declarations()}}})},
      {"toolConfig", {{"functionCallingConfig", {{"mode", "AUTO"}}}}},
  };

  while (result.turns < opts_.max_turns) {
    ++result.turns;

    json request = base;
    request["contents"] = contents;
    if (opts_.temperature) request["generationConfig"] = {{"temperature", *opts_.temperature}};

    const json response = llm_.generate_content(request);

    // -- the model's reply
    const auto cands = response.find("candidates");
    if (cands == response.end() || !cands->is_array() || cands->empty()) {
      fail_no_content(response, nullptr);
    }
    const json &candidate = (*cands)[0];
    const auto content_it = candidate.find("content");
    if (content_it == candidate.end() || !content_it->is_object() || !content_it->contains("parts") ||
        !(*content_it)["parts"].is_array() || (*content_it)["parts"].empty()) {
      fail_no_content(response, &candidate);
    }

    // Kept exactly as received (including any thoughtSignature) for the next turn.
    json content = *content_it;
    if (!content.contains("role")) content["role"] = "model";
    contents.push_back(content);

    // -- split the parts into tool calls and visible text
    std::vector<const json *> calls;
    std::string text;
    for (const json &part : content["parts"]) {
      if (!part.is_object()) continue;
      if (part.contains("functionCall") && part["functionCall"].is_object()) {
        calls.push_back(&part["functionCall"]);
      } else if (part.contains("text") && part["text"].is_string() && !part.value("thought", false)) {
        text += part["text"].get<std::string>();
      }
    }

    if (calls.empty()) { // no more tool calls: the model is done
      result.summary = trim_end(text);
      return result;
    }
    if (opts_.verbose && !text.empty()) std::cerr << "  model: " << clip(trim_end(text)) << "\n";

    // -- run every call, answering each one in order
    json responses = json::array();
    for (std::size_t i = 0; i < calls.size(); ++i) {
      const json &fc = *calls[i];
      const std::string name = string_field(fc, "name");
      const json args = fc.contains("args") ? fc["args"] : json::object();

      json out;
      if (i >= kMaxCallsPerTurn) {
        out = {{"error", "too many tool calls in one turn; this one was skipped. Make fewer calls per turn."}};
      } else {
        out = dispatch_tool(name, args, plan_);
      }
      if (!out.is_object()) out = {{"result", out}};

      if (opts_.verbose) {
        std::cerr << "  > " << name << " " << clip(args.dump(-1, ' ', false, json::error_handler_t::replace)) << "\n"
                  << "    " << clip(out.dump(-1, ' ', false, json::error_handler_t::replace)) << "\n";
      }

      json fr = {{"name", name}, {"response", out}};
      if (fc.contains("id")) fr["id"] = fc["id"];
      responses.push_back({{"functionResponse", std::move(fr)}});
    }
    contents.push_back({{"role", "user"}, {"parts", std::move(responses)}});
  }

  result.hit_turn_limit = true;
  result.summary = "Stopped after " + std::to_string(result.turns) +
                   " turns without finishing; the changes planned so far are shown for review.";
  return result;
}

} // namespace da
