#include "ironmx/share_library.h"
#include "ironmx/chat_colours.h"

#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace ironmx {
namespace {

namespace fs = std::filesystem;

bool legalWireName(const std::string &name)
{
    return !name.empty() && name.size() <= 512 &&
           std::all_of(name.begin(), name.end(), [](unsigned char ch) {
               return ch >= 32 && ch != 127 && ch != '"';
           });
}

// Peers expect Windows paths in Windows-1252. A name that cannot be written
// that way without loss is not shared.
std::string wirePart(const fs::path &part)
{
    const auto text = part.generic_u8string();
    const auto wire = legacyWire(text);
    if (text.find('\\') != text.npos ||
        std::count(wire.begin(), wire.end(), '?') != std::count(text.begin(), text.end(), '?'))
        return {};
    return wire;
}

bool inside(const fs::path &root, const fs::path &file)
{
    auto part = file.begin();
    for (const auto &expected : root) {
        if (part == file.end() || *part++ != expected)
            return false;
    }
    return part != file.end();
}

} // namespace

bool sharedType(const std::string &extensions, const fs::path &file)
{
    if (extensions.empty())
        return true;
    auto extension = file.extension().generic_u8string();
    if (extension.size() < 2)
        return false;
    for (auto &c : extension)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    extension = ' ' + extension.substr(1) + ' ';
    return (' ' + extensions + ' ').find(extension) != std::string::npos;
}

bool walkSharedFolders(const std::vector<SharedFolderRule> &rules, const std::function<bool(FoundFolder &)> &folder)
{
    std::set<fs::path> visited, roots;
    std::map<std::string, std::vector<fs::path>> names; // Two shared folders can have the same name.
    for (const auto &rule : rules) {
        FoundFolder top;
        std::error_code error;
        const auto status = fs::symlink_status(rule.path, error);
        const auto root = error || !fs::is_directory(status) ? fs::path{} : fs::canonical(rule.path, error);
        if (error || root.empty() || root == root.root_path() || root.filename().generic_u8string().front() == '.' ||
            !roots.insert(root).second) {
            top.skipped = 1;
            if (!folder(top))
                return false;
            continue;
        }
        std::vector<std::pair<fs::path, std::string>> waiting{{root, wirePart(root.filename())}};
        while (!waiting.empty()) {
            FoundFolder found;
            found.root = root;
            std::tie(found.path, found.wireName) = std::move(waiting.back());
            waiting.pop_back();
            // A folder inside another shared folder is listed only once.
            if (!visited.insert(found.path).second)
                continue;
            auto &same = names[found.wireName];
            fs::directory_iterator entry(found.path, error);
            if (error)
                ++found.skipped;
            for (; !error && entry != fs::directory_iterator{}; entry.increment(error)) {
                const auto &path = entry->path();
                const auto leaf = path.filename().generic_u8string();
                std::error_code problem;
                const auto type = entry->symlink_status(problem);
                if (problem || leaf.empty() || leaf.front() == '.' || leaf.find(".ironmx-") != std::string::npos ||
                    fs::is_symlink(type)) {
                    ++found.skipped;
                } else if (fs::is_directory(type)) {
                    if (!rule.recursive)
                        continue;
                    if (const auto part = wirePart(path.filename()); part.empty() || found.wireName.empty())
                        ++found.skipped;
                    else
                        waiting.emplace_back(path, found.wireName + '\\' + part);
                } else if (fs::is_regular_file(type) && sharedType(rule.extensions, path)) {
                    const auto part = wirePart(path.filename());
                    const auto wire = found.wireName + '\\' + part;
                    const auto size = fs::file_size(path, problem);
                    const auto modified = problem ? fs::file_time_type{} : fs::last_write_time(path, problem);
                    const bool taken = std::any_of(same.begin(), same.end(), [&](const auto &other) {
                        std::error_code none;
                        return fs::exists(fs::symlink_status(other / path.filename(), none));
                    });
                    if (problem || taken || part.empty() || found.wireName.empty() || !legalWireName(wire))
                        ++found.skipped;
                    else
                        found.files.push_back({root, path, wire, size, modified, {}});
                }
            }
            if (error)
                ++found.skipped;
            same.push_back(found.path);
            if (!folder(found))
                return false;
        }
    }
    return true;
}

SharedIndex indexSharedFolderRules(const std::vector<SharedFolderRule> &rules)
{
    SharedIndex result;
    walkSharedFolders(rules, [&](FoundFolder &found) {
        result.skipped += found.skipped;
        for (auto &file : found.files) {
            file.media = readMediaInfo(file.path);
            result.files.push_back(std::move(file));
        }
        return true;
    });
    std::sort(result.files.begin(), result.files.end(),
        [](const auto &a, const auto &b) { return a.wireName < b.wireName; });
    return result;
}

SharedIndex indexSharedFolders(const std::vector<std::filesystem::path> &folders)
{
    std::vector<SharedFolderRule> rules;
    for (const auto &folder : folders)
        rules.push_back({folder, {}, true});
    return indexSharedFolderRules(rules);
}

bool sharedFileUnchanged(const SharedFile &file)
{
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(file.path, error)) || error)
        return false;
    const auto current = fs::canonical(file.path, error);
    if (error || current != file.path || !inside(file.root, current))
        return false;
    const auto size = fs::file_size(current, error);
    if (error || size != file.size)
        return false;
    const auto modified = fs::last_write_time(current, error);
    return !error && modified == file.modified;
}

} // namespace ironmx
