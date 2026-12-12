#include "tools.h"

namespace da {

void to_json(json &j, const Entry &entry) {
  j = json{{{"name", entry.name},
            {"type", entry.type},
            {"size", entry.size},
            {"extension", entry.extension},
            {"modified", entry.modified},
            {"staged", entry.staged}}};
}

json tool_declarations() {
  return {
      {{"name", "list_directory"},
       {"description", "List the contents of a folder."},
       {"parameters",
        {{"type", "OBJECT"},
         {"properties",
          {{"path", {{"type", "STRING"}, {"description", "Folder path"}}}}},
         {"required", {"path"}}}}},
      {{"name", "create_directory"},
       {"description", "Create a new folder."},
       {"parameters",
        {{"type", "OBJECT"},
         {"properties",
          {{"path", {{"type", "STRING"}, {"description", "New folder path"}}}}},
         {"required", {"path"}}}}},
      {{"name", "move_item"},
       {"description",
        "Move a file or folder into another folder. The item keeps its name."},
       {"parameters",
        {{"type", "OBJECT"},
         {"properties",
          {{"source",
            {{"type", "STRING"},
             {"description", "File or folder to move (Path relative to desktop root, eg. 'notes.txt or 'Projects/a.png')"}}},
           {"destination_folder",
            {{"type", "STRING"},
             {"description", "Folder to move into (full path)"}}}}},
         {"required", {"source", "destination_folder"}}}}}};
}

// Runs one tool call deterministically. Validates argument types itself.
// Never throws: ToolError and any std::exception become {"error": ...}.
json dispatch_tool(const std::string &name, const json &args, Plan &plan) {}

namespace {

json list_directory(const std::string &path, Plan &plan) {
  try {
    bool truncated = false;
    auto entries = plan.list(path, kListLimit, truncated);
    return {{"entries", entries}, {"truncated", truncated}};
  } catch (const std::exception &e) {
    return {{"error", e.what()}};
  }
}

json create_directory(const std::string &path, Plan &plan) {
  try {
    plan.stage_create_dir(path);
    return {{"result", "Directory created."}};
  } catch (const std::exception &e) {
    return {{"error", e.what()}};
  }
}

json move_item(const std::string &source, const std::string &destination_folder,
               Plan &plan) {
  try {
    plan.stage_move(source, destination_folder);
    return {{"result", "Item staged for moving."}};
  } catch (const std::exception &e) {
    return {{"error", e.what()}};
  }
}
} // namespace
} // namespace da