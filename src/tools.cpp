#include "tools.h"

namespace da {

using json = nlohmann::json;

// The full tool surface the model gets. Nothing here can delete, rename,
// edit, or read file contents. The only mutations are staged into the Plan.
//
//   list_directory(path)                     -> {"entries": [...], "truncated": bool}
//   create_directory(path)                   -> {"result": "..."}
//   move_item(source, destination_folder)    -> {"result": "..."}   (keeps the name)
//
// On refusal every tool returns {"error": "..."} so the model can adapt.

// Vertex `functionDeclarations` array. Parameter schemas use the OpenAPI
// subset Vertex expects, e.g.
//   {"name": "move_item",
//    "description": "...",
//    "parameters": {"type": "OBJECT",
//                   "properties": {"source": {"type": "STRING", "description": "..."},
//                                  "destination_folder": {"type": "STRING", ...}},
//                   "required": ["source", "destination_folder"]}}
json tool_declarations();

// Runs one tool call deterministically. Validates argument types itself.
// Never throws: ToolError and any std::exception become {"error": ...}.
json dispatch_tool(const std::string& name, const json& args, Plan& plan);



json list_directory(const std::string& path, Plan& plan) {
    return {{"entries", plan.list(path, kListLimit, /*truncated=*/false)}};     
}

json create_directory(const std::string& path, Plan& plan) {
    plan.stage_create_dir(path);
    return {{"result", "Directory staged for creation."}};
}

json move_item(const std::string& source, const std::string& destination_folder, Plan& plan) {
    plan.stage_move(source, destination_folder);
    return {{"result", "Item staged for moving."}};
}

// Max entries a single list_directory returns.
inline constexpr std::size_t kListLimit = 500;

}  // namespace da