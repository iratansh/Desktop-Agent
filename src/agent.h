#pragma once

#include <optional>
#include <string>

#include "plan.h"
#include "vertex_client.h"

namespace da {

struct AgentOptions {
  int max_turns = 30;   // model round-trips before giving up
  bool verbose = true;  // log each tool call + result to stderr

  // Unset = the model's default. Gemini 3-series models are meant to run at
  // their default temperature; lowering it can make them loop.
  std::optional<double> temperature;
};

struct AgentResult {
  std::string summary;  // the model's final text
  int turns = 0;
  bool hit_turn_limit = false;  // the plan so far is still valid to review
};

// The tool-calling loop:
//
// request = {
//   "systemInstruction": {"parts": [{"text": kSystemPrompt}]},
//   "contents": [ ...history... ],
//   "tools": [{"functionDeclarations": tool_declarations()}],
//   "toolConfig": {"functionCallingConfig": {"mode": "AUTO"}},
//   "generationConfig": {"temperature": ...}      (only if opts.temperature is set)
// }
//
// Each turn:
//   1. content = response["candidates"][0]["content"]. Append it to history
//      UNCHANGED (role "model"). Newer Gemini models attach `thoughtSignature`
//      to parts and expect them back.
//   2. For each part with "functionCall": {"name", "args", optional "id"},
//      call dispatch_tool() and collect
//        {"functionResponse": {"name": ..., "response": <result object>, "id"?: ...}}
//   3. If there were calls, append {"role": "user", "parts": [responses...]}
//      and loop. Otherwise the model is done: return its text parts (skip
//      parts with "thought": true).
// If a candidate has no content, throw with its finishReason.
class Agent {
 public:
  Agent(VertexClient& llm, Plan& plan, AgentOptions opts = {});

  AgentResult run(const std::string& goal);

 private:
  VertexClient& llm_;
  Plan& plan_;
  AgentOptions opts_;
};

}  // namespace da
