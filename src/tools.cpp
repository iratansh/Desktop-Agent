#include "tools.h"

namespace da {

void to_json(json &j, const Entry &entry) {
  j = json{{"name", entry.name},
           {"type", entry.type},
           {"size", entry.size},
           {"extension", entry.extension},
           {"modified", entry.modified},
           {"staged", entry.staged}};
}

json tool_declarations() {
  return {
      {{"name", "list_directory"},
       {"description",
        "List the contents of a folder as it will look once all staged changes "
        "are applied. Omit 'path' (or use '') to list the desktop root."},
       {"parameters",
        {{"type", "OBJECT"},
         {"properties",
          {{"path",
            {{"type", "STRING"},
             {"description", "Folder path relative to the desktop root, e.g. "
                             "'' for the root or 'Projects'."}}}}}}}},
      {{"name", "create_directory"},
       {"description", "Stage the creation of a new folder."},
       {"parameters",
        {{"type", "OBJECT"},
         {"properties",
          {{"path",
            {{"type", "STRING"},
             {"description", "New folder path relative to the desktop root, "
                             "e.g. 'Images' or 'Projects/2026'."}}}}},
         {"required", {"path"}}}}},
      {{"name", "move_item"},
       {"description", "Stage moving a file or folder into an existing folder. "
                       "The item keeps its name."},
       {"parameters",
        {{"type", "OBJECT"},
         {"properties",
          {{"source",
            {{"type", "STRING"},
             {"description", "Item to move, relative to the desktop root, "
                             "e.g. 'notes.txt' or 'Projects/a.png'."}}},
           {"destination_folder",
            {{"type", "STRING"},
             {"description", "Existing folder to move into, relative to the "
                             "desktop root, e.g. 'Images'. Use '' for the "
                             "root."}}}}},
         {"required", {"source", "destination_folder"}}}}}};
}

namespace {

// The three tools throw ToolError on refusal; dispatch_tool turns that into
// {"error": ...} for the model.

json list_directory(const std::string &path, Plan &plan) {
  bool truncated = false;
  auto entries = plan.list(path, kListLimit, truncated);
  return {{"entries", entries}, {"truncated", truncated}};
}

json create_directory(const std::string &path, Plan &plan) {
  return {{"result", plan.stage_create_dir(path)}};
}

json move_item(const std::string &source, const std::string &destination_folder,
               Plan &plan) {
  return {{"result", plan.stage_move(source, destination_folder)}};
}

// Reads args[key] as a string. A missing key yields `fallback` if one is given,
// otherwise it is an error. A present key of the wrong type is always an error.
std::string get_string(const json &args, const char *key,
                       const std::string *fallback = nullptr) {
  auto it = args.find(key);
  if (it == args.end() || it->is_null()) {
    if (fallback) return *fallback;
    throw ToolError(std::string("missing required argument '") + key + "'");
  }
  if (!it->is_string()) {
    throw ToolError(std::string("argument '") + key + "' must be a string");
  }
  return it->get<std::string>();
}

}  // namespace

// Runs one tool call deterministically. Validates argument types itself.
// Never throws: ToolError and any std::exception become {"error": ...}.
json dispatch_tool(const std::string &name, const json &args, Plan &plan) {
  try {
    // Models sometimes send null instead of {} when a tool has no arguments.
    static const json no_args = json::object();
    const json &a = args.is_null() ? no_args : args;
    if (!a.is_object()) throw ToolError("arguments must be a JSON object");

    if (name == "list_directory") {
      const std::string root;
      return list_directory(get_string(a, "path", &root), plan);
    }
    if (name == "create_directory") {
      return create_directory(get_string(a, "path"), plan);
    }
    if (name == "move_item") {
      return move_item(get_string(a, "source"),
                       get_string(a, "destination_folder"), plan);
    }
    throw ToolError("unknown tool '" + name + "'");
  } catch (const std::exception &e) {
    return {{"error", e.what()}};
  } catch (...) {
    return {{"error", "unexpected internal error"}};
  }
}

}  // namespace da
