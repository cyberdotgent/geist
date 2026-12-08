// Copyright 2026 Yvan Janssens
// SPDX-License-Identifier: Apache-2.0

// mod_geist: browse IBM BookManager BOO books over HTTP.
//
// A book is addressed by its own path in the document root, so a book at
// htdocs/packet.boo is served from /packet.boo, and everything it contains
// hangs below that:
//
//   /packet.boo                 the book index
//   /packet.boo/topic/<id>      one rendered topic
//   /packet.boo/object/<id>     one stored image
//   /packet.boo/download        the BOO file itself
//   /packet.boo/asset/<name>    the module's own CSS, JS and icons
//
// With `BooIndex On`, a directory holding books is itself browsable, after
// BookServer's bookshelf page:
//
//   /books/                     every .boo in that directory, by title
//
// A book's identity in this URL space is its *file path*, never its document
// number.  Routing on the document number would make serving one book depend
// on scanning its whole directory, which would cost the module its property
// that a lone .boo dropped anywhere is servable with no configuration at all;
// it would also need BookServer's revision picker, since two revisions of one
// document share a number but are two files.  The document number stays a
// resolution input -- the shelf can map it back to a filename -- not an
// address.
//
// libgeist renders a book but does not decide what a link means; this module
// brings its own URL space, link map and page chrome, exactly as the Qt
// reader brings its own. Nothing here is shared with it.

#include "geist/boo.hpp"

#include "assets.hpp"

#include "config.hpp"
#include "http_cache.hpp"
#include "index_warming.hpp"
#include "machine/json.hpp"
#include "mcp/mcp.hpp"
#include "rest/openapi.hpp"
#include "rest/rest.hpp"
#include "service/catalog.hpp"
#include "shelf_index.hpp"
#include "geist/version.hpp"

#include <httpd.h>
#include <http_config.h>
#include <http_core.h>
#include <http_log.h>
#include <http_protocol.h>
#include <http_request.h>
#include <apr_file_info.h>
#include <apr_strings.h>
#include <apr_time.h>
#include <apr_uri.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

extern "C" module AP_MODULE_DECLARE_DATA geist_module;

// Gives the APLOG_* macros this module's log index.
APLOG_USE_MODULE(geist);

namespace {

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

using namespace geist_apache;

// A book, opened once per process and shared by every worker thread.
// libgeist documents that after open() every const operation on a document
// and its TOC entries is safe from any number of threads with no external
// synchronisation, which is exactly what a threaded MPM needs.
struct Book {
  std::unique_ptr<geist::BooDocument> document;
  std::string identity;

  // Where a cross reference spelled in this book actually lands. Built once,
  // lazily, because harvesting it renders every topic.
  struct Destination {
    std::string topic;
    std::string fragment;
    std::string resource;
  };
  std::map<std::string, Destination> links;
  bool links_built = false;
  std::mutex links_mutex;
};

std::mutex& cache_mutex() {
  static std::mutex mutex;
  return mutex;
}

std::unordered_map<std::string, std::shared_ptr<Book>>& cache() {
  static std::unordered_map<std::string, std::shared_ptr<Book>> books;
  return books;
}

// ---------------------------------------------------------------------------
// Shelf cache
// ---------------------------------------------------------------------------
//
// Two caches, because the two kinds of state have opposite economics.
//
// A book's *identity* -- what a listing shows -- costs about a millisecond to
// read with `geist::probe_book` and a couple of hundred bytes to keep, so it
// is cached per file against its live file metadata. shelf_index.cpp also
// persists those identities in per-directory snapshots shared across child
// processes and restarts. Only files whose identity changed are re-probed.
//
// The rendered *shelf* is a derived aggregate over all of them -- sorted,
// deduplicated, serialised -- and reasoning about repairing one in place is
// exactly the fiddly work worth refusing.  It is thrown away whole whenever
// the directory's signature changes and rebuilt from the cached identities,
// which costs milliseconds because no book is re-read.

// The rendered listing for one directory.
struct Shelf {
  std::string signature; // what the directory looked like when this was built
  std::string html;
};

std::mutex& shelf_mutex() {
  static std::mutex mutex;
  return mutex;
}

// Keyed by the directory's full path.
std::map<std::string, std::shared_ptr<Shelf>>& shelf_cache() {
  static std::map<std::string, std::shared_ptr<Shelf>> shelves;
  return shelves;
}

// Held across a rebuild so that a directory whose signature just changed is
// rebuilt once rather than once per concurrent request. The rebuilders that
// lose the race re-check the cache and find the finished shelf.
std::mutex& shelf_build_mutex() {
  static std::mutex mutex;
  return mutex;
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

// Whether a name carries the .boo extension.
//
// Case-insensitive, because these books predate case-sensitive filesystems
// and a corpus routinely carries both `GC28-1251-08.boo` and `ACPZMST1.BOO`.
// The dot is part of the comparison, so an extension is what matches and a
// name merely *ending* in those letters -- `otherfileboo` -- does not.
bool ends_with_boo(const char* path) {
  if (path == nullptr) {
    return false;
  }
  const std::string value(path);
  if (value.size() < 4) {
    return false;
  }
  std::string tail = value.substr(value.size() - 4);
  std::transform(tail.begin(), tail.end(), tail.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return tail == ".boo";
}

// Percent-decoding for one path segment. httpd's own helpers differ across
// releases, and a path segment is small enough to decode directly.
std::string url_decode(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  const auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (std::size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '%' && i + 2 < value.size()) {
      const int hi = hex(value[i + 1]);
      const int lo = hex(value[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(value[i]);
  }
  return out;
}

const char* esc(request_rec* r, const std::string& value) {
  return ap_escape_html(r->pool, value.c_str());
}

// A path segment, safe to place in a URL.
std::string seg(request_rec* r, const std::string& value) {
  return ap_escape_path_segment(r->pool, value.c_str());
}

// The book's own URL: the request URI with any path info removed.
std::string base_uri(request_rec* r) {
  std::string uri(r->uri != nullptr ? r->uri : "");
  const std::string info(r->path_info != nullptr ? r->path_info : "");
  if (!info.empty() && uri.size() >= info.size() &&
      uri.compare(uri.size() - info.size(), info.size(), info) == 0) {
    uri.erase(uri.size() - info.size());
  }
  while (uri.size() > 1 && uri.back() == '/') {
    uri.pop_back();
  }
  return uri;
}

// A topic of this book by id, whether or not its contents page lists it.
const geist::TopicInfo* find_topic(const Book& book, const std::string& id) {
  for (const auto& topic : book.document->topics()) {
    if (topic.id.size() == id.size() &&
        strcasecmp(topic.id.c_str(), id.c_str()) == 0) {
      return &topic;
    }
  }
  return nullptr;
}

// How deeply a topic sits, from its own numbering.
//
// Not from the heading level it states: those are the author's numbering
// scheme, not a depth, and books do not agree on one. A reference book runs
// `:H1 :H2 :H3 :H4` while a tutorial runs `:H1 :H3 :H5` for the same three
// levels of nesting, so reading the digit as a depth indents the second book
// twice as far as it should.
//
// The id says it plainly and every book spells it the same way: `1.0` is a
// chapter, `7.1` a section within one, `1.2.4.2` three deep. A trailing `.0`
// marks the chapter itself rather than a level, and a named topic -- COVER,
// PREFACE -- sits at the top.
unsigned topic_depth(const std::string& id) {
  std::size_t parts = 0;
  bool numeric = false;
  for (std::size_t begin = 0; begin <= id.size();) {
    const auto dot = id.find('.', begin);
    const auto end = dot == std::string::npos ? id.size() : dot;
    const auto part = id.substr(begin, end - begin);
    if (part.empty()) {
      return 0;
    }
    for (const char c : part) {
      if (std::isdigit(static_cast<unsigned char>(c)) == 0) {
        return 0; // not a numbered topic
      }
    }
    numeric = true;
    // A trailing `.0` names the chapter, not a level inside it.
    if (!(part == "0" && end == id.size() && parts > 0)) {
      ++parts;
    }
    if (dot == std::string::npos) {
      break;
    }
    begin = dot + 1;
  }
  if (!numeric || parts == 0) {
    return 0;
  }
  return static_cast<unsigned>(parts - 1);
}

// The URL of the directory a book sits in, which is where its shelf is.
// `/books/packet.boo` is shelved at `/books/`, and `/packet.boo` at `/`.
std::string shelf_uri(const std::string& base) {
  const auto slash = base.find_last_of('/');
  if (slash == std::string::npos) {
    return "/";
  }
  return base.substr(0, slash + 1);
}

// The directory a requested book sits in.
std::string book_directory(request_rec* r) {
  const std::string path(r->filename != nullptr ? r->filename : "");
  const auto slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

// The first line of `<directory>/.title`, if it has one.
//
// A shelf's name belongs with the books rather than in httpd's configuration:
// a library is moved, copied and served from more than one place, and its
// name should travel with it. The file is read as one line of plain text --
// no markup, no continuation -- and is escaped like any other content the
// module did not generate.
std::optional<std::string> shelf_title_file(const std::string& directory) {
  std::ifstream input(directory + "/.title");
  if (!input) {
    return std::nullopt;
  }
  std::string line;
  if (!std::getline(input, line)) {
    return std::nullopt;
  }
  // A stray CR from a DOS-formatted file is not part of the name.
  while (!line.empty() && (line.back() == '\r' || line.back() == ' ' ||
                           line.back() == '\t')) {
    line.pop_back();
  }
  std::size_t begin = 0;
  while (begin < line.size() && (line[begin] == ' ' || line[begin] == '\t')) {
    ++begin;
  }
  line.erase(0, begin);
  if (line.empty()) {
    return std::nullopt;
  }
  // A name, not a document: enough for a heading and no more.
  if (line.size() > 200) {
    line.resize(200);
  }
  return line;
}

// What to call this shelf, most specific first: the operator's directive, the
// name the directory carries, then the URL it is served from -- the last of
// which reads like mod_autoindex's "Index of /path", because that is what a
// reader of an unnamed directory listing already expects.
std::string shelf_heading(const std::string& directory, const std::string& uri,
                          DirConfig* config) {
  if (config != nullptr && config->index_title != nullptr) {
    return config->index_title;
  }
  const auto named = shelf_title_file(directory);
  if (named.has_value()) {
    return *named;
  }
  std::string path(uri.empty() ? "/" : uri);
  while (path.size() > 1 && path.back() == '/') {
    path.pop_back();
  }
  return "Book Index of " + path;
}

DirConfig* config_for(request_rec* r) {
  return static_cast<DirConfig*>(
      ap_get_module_config(r->per_dir_config, &geist_module));
}

bool version_hidden(DirConfig* config) {
  return config != nullptr && config->hide_version == Tri::on;
}

// `mod_geist/<version> libgeist/<version>`, after mod_ssl's habit of naming
// the library it is a front end for. The libgeist half is read at run time
// rather than baked in: with the two packaged apart, the module can be
// loaded against a libgeist it was not built against, and the version worth
// reporting is the one actually in the process.
std::string version_string() {
  std::string out = std::string("mod_geist/") + GEIST_MODULE_VERSION;
  out += " libgeist/";
  out += geist::library_version();
  return out;
}

bool download_allowed(DirConfig* config) {
  return config == nullptr || config->download != Tri::off;
}

const char* theme_attribute(DirConfig* config) {
  if (config == nullptr) {
    return "";
  }
  switch (config->theme) {
  case Theme::light:
    return " data-theme=\"light\"";
  case Theme::dark:
    return " data-theme=\"dark\"";
  case Theme::automatic:
  case Theme::unset:
    break;
  }
  return ""; // auto: let the browser decide via prefers-color-scheme.
}

// ---------------------------------------------------------------------------
// Book cache
// ---------------------------------------------------------------------------

std::shared_ptr<Book> open_book_path(request_rec* r, const std::string& path) {
  apr_finfo_t info{};
  const auto status = apr_stat(&info, path.c_str(),
      APR_FINFO_MIN | APR_FINFO_CTIME | APR_FINFO_IDENT, r->pool);
  if ((status != APR_SUCCESS && status != APR_INCOMPLETE) ||
      (info.valid & APR_FINFO_MIN) != APR_FINFO_MIN ||
      info.filetype != APR_REG) {
    return nullptr;
  }

  const std::string key(path);
  const auto identity = http_file_identity(info);
  {
    std::lock_guard<std::mutex> guard(cache_mutex());
    const auto found = cache().find(key);
    // A rebuilt book must not be served from a stale parse.
    if (found != cache().end() && found->second->identity == identity) {
      return found->second;
    }
  }

  auto book = std::make_shared<Book>();
  try {
    book->document = std::make_unique<geist::BooDocument>(
        geist::BooDocument::open(path));
  } catch (const std::exception& error) {
    ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r, "mod_geist: cannot open %s: %s",
                  path.c_str(), error.what());
    return nullptr;
  }
  book->identity = identity;

  std::lock_guard<std::mutex> guard(cache_mutex());
  cache()[key] = book;
  return book;
}

std::shared_ptr<Book> open_book(request_rec* r) {
  return open_book_path(r, r->filename != nullptr ? r->filename : "");
}

service::Catalog shelf_catalog(request_rec* r, const std::string& directory) {
  const auto files = scan_shelf(r->pool, directory.c_str());
  auto* server_config = static_cast<ServerConfig*>(ap_get_module_config(
      r->server->module_config, &geist_module));
  const auto entries = shelf_entries(
      r->server, r->pool, directory,
      server_config != nullptr ? server_config->cache_dir : nullptr, files);

  std::map<std::string, std::string> paths;
  for (const auto& file : files) {
    // A machine book id must remain confined to the immediate shelf. The
    // human shelf historically follows symlinks, but APIs must never turn a
    // disclosed name into a path outside the configured authorization root.
    apr_finfo_t link_info{};
    const auto status = apr_stat(&link_info, file.path.c_str(),
                                 APR_FINFO_TYPE | APR_FINFO_LINK, r->pool);
    if (status == APR_SUCCESS && link_info.filetype == APR_REG) {
      paths.emplace(file.name, file.path);
    }
  }

  std::vector<service::BookSource> sources;
  sources.reserve(entries.size());
  for (const auto& entry : entries) {
    const auto path = paths.find(entry.filename);
    if (path == paths.end()) {
      continue;
    }
    service::BookSummary summary;
    summary.id = entry.filename;
    summary.title = entry.title;
    summary.document_number = entry.document_number;
    summary.built = entry.built;
    summary.size = entry.size > 0 ? static_cast<std::uint64_t>(entry.size) : 0;
    summary.readable = entry.readable;
    summary.status = !entry.readable ? "bad"
                     : entry.degraded ? "degraded"
                                      : "good";
    const std::string book_path = path->second;
    sources.push_back({std::move(summary), [r, book_path]() {
      auto book = open_book_path(r, book_path);
      if (book == nullptr) {
        return std::shared_ptr<const geist::BooDocument>();
      }
      return std::shared_ptr<const geist::BooDocument>(book,
                                                       book->document.get());
    }});
  }
  return service::Catalog(std::move(sources));
}

void ensure_links(Book& book) {
  std::lock_guard<std::mutex> guard(book.links_mutex);
  if (book.links_built) {
    return;
  }
  // The flag is raised only once the map is complete. Raising it first lets a
  // second thread return from here while this one is still emplacing, and
  // every caller reads `book.links` unlocked once this returns -- a read of a
  // std::map being written by another thread. Whoever loses the race must
  // block on the mutex instead, so that the map every reader sees is finished
  // and thereafter never mutated.
  for (const auto& entry : book.document->table_of_contents()) {
    for (const auto& target : entry.link_targets()) {
      const Book::Destination destination{entry.id, target.fragment,
                                          target.resource};
      book.links.emplace(target.id, destination);
      // A figure or table is spelled both bare and with its object prefix.
      if (target.kind == geist::LinkTargetKind::figure) {
        book.links.emplace("FIG" + target.id, destination);
      } else if (target.kind == geist::LinkTargetKind::table) {
        book.links.emplace("TBL" + target.id, destination);
      }
    }
  }
  book.links_built = true;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

geist::HtmlRenderOptions render_options(request_rec* r, Book& book,
                                        const std::string& base,
                                        const std::string& current_topic) {
  ensure_links(book);

  geist::HtmlRenderOptions options;
  options.resolve_topic =
      [r, base](const std::string& id) -> std::optional<std::string> {
    return base + "/topic/" + seg(r, id);
  };
  // Only the book's own stored objects live under /object/. Anything else is
  // a reference the book spells itself -- an image on a server, say -- and is
  // published exactly as written, as BookServer does.
  options.resolve_resource =
      [r, &book, base](const std::string& id) -> std::optional<std::string> {
    for (const auto& entry : book.document->resources()) {
      if (entry.id == id) return base + "/object/" + seg(r, id);
    }
    return std::nullopt;
  };
  options.resolve_anchor =
      [r, &book, base, current_topic](
          const std::string& spelled) -> std::optional<std::string> {
    const auto found = book.links.find(spelled);
    if (found == book.links.end()) {
      // A generated list -- contents, index, the figure and table lists --
      // names a topic by the topic's own id, which is not a link target any
      // topic reports. Without this every entry of those lists is dead.
      if (book.document->find_toc_entry(spelled) != nullptr) {
        return base + "/topic/" + seg(r, spelled);
      }
      return std::nullopt; // A genuinely local anchor; "#id" reaches it.
    }
    if (!found->second.resource.empty()) {
      static const std::string marker = "resource:";
      const auto& reference = found->second.resource;
      const auto id = reference.compare(0, marker.size(), marker) == 0
                          ? reference.substr(marker.size())
                          : reference;
      return base + "/object/" + seg(r, id);
    }
    if (found->second.topic == current_topic) {
      return found->second.fragment.empty()
                 ? std::nullopt
                 : std::optional<std::string>("#" + found->second.fragment);
    }
    std::string url = base + "/topic/" + seg(r, found->second.topic);
    if (!found->second.fragment.empty()) {
      url += "#" + found->second.fragment;
    }
    return url;
  };
  return options;
}

std::string asset_url(const std::string& base, const std::string& name) {
  for (const auto& asset : geist_httpd::kEmbeddedAssets)
    if (name == asset.name)
      return base + "/asset/" + name + "?v=" + asset.fingerprint;
  return base + "/asset/" + name;
}

void emit_head(request_rec* r, Book& book, const std::string& base,
               const std::string& title, DirConfig* config) {
  const auto& properties = book.document->book_properties();
  const std::string book_title =
      properties.title.empty() ? properties.short_title : properties.title;

  ap_rprintf(r,
             "<!doctype html>\n<html lang=\"en\"%s>\n<head>\n"
             "<meta charset=\"utf-8\">\n"
             "<meta name=\"viewport\" content=\"width=device-width, "
             "initial-scale=1\">\n"
             "<title>%s</title>\n"
             "<link rel=\"stylesheet\" href=\"%s\">\n"
             "<link rel=\"stylesheet\" href=\"%s\">\n"
             "<link rel=\"icon\" href=\"%s\">\n"
             "</head>\n<body>\n",
             theme_attribute(config),
             esc(r, title.empty() ? book_title : title + " - " + book_title),
             asset_url(base, "book.css").c_str(),
             asset_url(base, "geist.css").c_str(),
             asset_url(base, "icons/index.svg").c_str());
}

void emit_button(request_rec* r, const std::string& base, const char* icon,
                 const std::string& href, const char* label, bool enabled) {
  const auto image = asset_url(base, std::string("icons/") + icon + ".svg");
  if (enabled) {
    ap_rprintf(r,
               "<a class=\"geist-btn\" href=\"%s\" title=\"%s\" "
               "aria-label=\"%s\"><img src=\"%s\" alt=\"\">"
               "</a>\n",
               href.c_str(), label, label, image.c_str());
  } else {
    ap_rprintf(r,
               "<span class=\"geist-btn\" aria-disabled=\"true\" title=\"%s\">"
               "<img src=\"%s\" alt=\"%s\"></span>\n",
               label, image.c_str(), label);
  }
}

// The toolbar, after BookServer's banner: index, contents, previous, next,
// then the book's identity, then download and details.
void emit_toolbar(request_rec* r, Book& book, const std::string& base,
                  const std::string& current_topic, DirConfig* config) {
  // Printed contents may omit real topics (for example, notes on a table).
  // Use the same complete source order as the sidebar, including when the
  // current topic itself is absent from the printed contents.
  const auto& topics = book.document->topics();
  const auto& properties = book.document->book_properties();

  std::string previous;
  std::string next;
  if (!current_topic.empty()) {
    for (std::size_t i = 0; i < topics.size(); ++i) {
      if (topics[i].id != current_topic) {
        continue;
      }
      if (i > 0) {
        previous = base + "/topic/" + seg(r, topics[i - 1].id);
      }
      if (i + 1 < topics.size()) {
        next = base + "/topic/" + seg(r, topics[i + 1].id);
      }
      break;
    }
  }

  ap_rputs("<header class=\"geist-bar\">\n", r);
  // A book reached from a shelf needs the way back. The shelf is the
  // directory the book sits in, and `BooIndex` is a per-directory setting, so
  // a book's own merged configuration already says whether its directory
  // lists itself -- no second lookup, and no link offered to a directory that
  // would not answer with a shelf.
  if (config != nullptr && config->index == Tri::on) {
    // Named the same thing the shelf names itself, so the way back reads the
    // same from both ends. The label reaches an attribute, and part of it can
    // come from a file, so it is escaped like any other such content.
    const std::string directory = book_directory(r);
    const std::string label =
        shelf_heading(directory, shelf_uri(base), config);
    emit_button(r, base, "shelf", shelf_uri(base), esc(r, label), true);
  }
  emit_button(r, base, "index", base, "Book index", true);
  emit_button(r, base, "contents", base, "Contents", true);
  emit_button(r, base, "prev", previous, "Previous topic", !previous.empty());
  emit_button(r, base, "next", next, "Next topic", !next.empty());

  const std::string title =
      properties.title.empty() ? properties.short_title : properties.title;
  ap_rprintf(r, "<span class=\"geist-title\">%s", esc(r, title));
  if (!properties.document_number.empty()) {
    ap_rprintf(r, "<span class=\"geist-doc\">%s</span>",
               esc(r, properties.document_number));
  }
  ap_rputs("</span>\n", r);

  if (download_allowed(config)) {
    emit_button(r, base, "download", base + "/download", "Download the book",
                true);
  }
  emit_button(r, base, "info", base, "Book details", true);
  ap_rputs("</header>\n", r);
}

void emit_toc(request_rec* r, Book& book, const std::string& base,
              const std::string& current_topic) {
  ap_rputs("<nav class=\"geist-toc\" aria-label=\"Contents\">\n"
           "<input id=\"geist-filter\" class=\"geist-filter\" type=\"search\" "
           "placeholder=\"Filter topics\" aria-label=\"Filter topics\">\n"
           "<ol id=\"geist-toc-list\">\n",
           r);
  // Every topic the book holds, in book order, at the depth its own heading
  // level states -- which is the tree the BookManager reader draws. Listing
  // only what the contents page prints hides real content behind a URL
  // nobody can discover.
  for (const auto& topic : book.document->topics()) {
    const bool current = topic.id == current_topic;
    ap_rprintf(r,
               "<li style=\"padding-left:%urem\"><a href=\"%s/topic/%s\"%s>"
               "<span class=\"geist-toc-id\">%s</span>%s</a></li>\n",
               topic_depth(topic.id), base.c_str(),
               seg(r, topic.id).c_str(),
               current ? " aria-current=\"page\"" : "", esc(r, topic.id),
               esc(r, topic.title));
  }
  ap_rputs("</ol>\n</nav>\n", r);
}

void emit_tail(request_rec* r, const std::string& base, DirConfig* config) {
  const bool show_api = config != nullptr && config->api == Tri::on;
  const bool show_mcp = config != nullptr && config->mcp == Tri::on;
  if (show_api || show_mcp || !version_hidden(config)) {
    const std::string shelf = shelf_uri(base);
    ap_rputs("<footer class=\"geist-footer\">", r);
    if (show_api) {
      ap_rprintf(r, "<a href=\"%s.geist/openapi.json\">API</a>",
                 shelf.c_str());
    }
    if (show_mcp) {
      ap_rprintf(r, "%s<a href=\"%s.geist/mcp/setup\">MCP</a>",
                 show_api ? " &middot; " : "", shelf.c_str());
    }
    if (!version_hidden(config)) {
      ap_rprintf(r, "%s%s", show_api || show_mcp ? " &middot; " : "",
                 esc(r, version_string()));
    }
    ap_rputs("</footer>\n", r);
  }
  ap_rprintf(r, "<script src=\"%s\"></script>\n</body>\n</html>\n",
             asset_url(base, "geist.js").c_str());
}

// ---------------------------------------------------------------------------
// Routes
// ---------------------------------------------------------------------------

bool write_response(request_rec* r, const void* data, std::size_t size) {
  constexpr std::size_t max_chunk = 1024u * 1024u;
  auto* next = static_cast<const unsigned char*>(data);
  while (size != 0) {
    const auto chunk = std::min(size, max_chunk);
    const int written = ap_rwrite(next, static_cast<int>(chunk), r);
    if (written <= 0 || static_cast<std::size_t>(written) > chunk) {
      return false;
    }
    next += written;
    size -= static_cast<std::size_t>(written);
  }
  return true;
}

int serve_index(request_rec* r, Book& book, const std::string& base,
                DirConfig* config) {
  ap_set_content_type(r, "text/html; charset=utf-8");
  const int conditional = http_cache_conditions(r,
      http_cache_key({http_renderer_identity(r, config), book.identity}));
  if (conditional != OK || r->header_only) return conditional;
  emit_head(r, book, base, std::string(), config);
  emit_toolbar(r, book, base, std::string(), config);
  ap_rputs("<div class=\"geist-shell\">\n", r);
  emit_toc(r, book, base, std::string());
  ap_rputs("<main class=\"geist-main\">\n<div class=\"geist-book\">\n", r);

  const auto& properties = book.document->book_properties();
  const auto& directory = book.document->directory();
  const auto& metadata = book.document->metadata();

  ap_rprintf(r, "<h1 class=\"geist-topic-head\">%s</h1>\n",
             esc(r, properties.title.empty() ? properties.short_title
                                             : properties.title));

  // The identity block BookServer puts above a book's contents.
  ap_rputs("<div class=\"geist-meta\"><table>\n", r);
  const auto meta_row = [&](const char* name, const std::string& value) {
    if (!value.empty()) {
      ap_rprintf(r, "<tr><td>%s</td><td>%s</td></tr>\n", name, esc(r, value));
    }
  };
  {
    // How far the book as a whole can be trusted, with libgeist's reason.
    const auto status = book.document->status();
    std::string value = status == geist::BookStatus::good       ? "Good"
                        : status == geist::BookStatus::degraded ? "Degraded"
                                                                : "Bad";
    if (!book.document->status_reason().empty())
      value += ": " + book.document->status_reason();
    meta_row("Status", value);
  }
  meta_row("Document Number", properties.document_number);
  // The fields BookManager's own Book Description panel shows. Each is
  // printed only when the book states it, so a book that leaves one blank --
  // as most do -- gains no empty row.
  meta_row("Date Published", properties.date);
  // "Date Built" rather than "Build Date", to sit unambiguously beside the
  // published date now that both appear.
  meta_row("Date Built", directory.date + " " + directory.time);
  meta_row("Build Version", properties.build_version.empty()
                                ? properties.version
                                : properties.build_version);
  std::string authors;
  for (const auto& author : properties.authors) {
    if (author.empty()) {
      continue;
    }
    if (!authors.empty()) {
      authors += ", ";
    }
    authors += author;
  }
  meta_row("Authors", authors);
  meta_row("Copyright", properties.copyright);
  meta_row("Security", properties.security);
  meta_row("Language", properties.language);
  meta_row("Topics", std::to_string(book.document->table_of_contents().size()));
  meta_row("Stored objects", std::to_string(book.document->resources().size()));
  meta_row("File size", std::to_string(metadata.file_size) + " bytes");
  ap_rputs("</table></div>\n", r);

  if (download_allowed(config)) {
    ap_rprintf(r,
               "<p><a href=\"%s/download\">Download this book</a></p>\n",
               base.c_str());
  }

  // The book's own contents topic, when it has one, so the index reads as
  // BookServer's does; otherwise the sidebar is the contents.
  const auto* contents = book.document->find_toc_entry("CONTENTS");
  if (contents != nullptr) {
    const auto options = render_options(r, book, base, "CONTENTS");
    const auto html = contents->html_fragment(options);
    if (!write_response(r, html.data(), html.size())) {
      return HTTP_INTERNAL_SERVER_ERROR;
    }
  }

  ap_rputs("</div>\n</main>\n</div>\n", r);
  emit_tail(r, base, config);
  return OK;
}

int serve_topic(request_rec* r, Book& book, const std::string& base,
                const std::string& topic_id, DirConfig* config) {
  // A book's contents page need not list every topic it holds: one reference
  // book lists 185 of its 1,128, leaving the rest -- real content, with
  // titles, that libgeist renders perfectly well -- answering 404. What the
  // book *has* is `topics()`; what its contents page chose to print is a
  // narrower thing, and only the first should decide what can be served.
  const auto* entry = book.document->find_toc_entry(topic_id);
  const auto* topic = find_topic(book, topic_id);
  if (entry == nullptr && topic == nullptr) {
    return HTTP_NOT_FOUND;
  }

  ap_set_content_type(r, "text/html; charset=utf-8");
  const int conditional = http_cache_conditions(r,
      http_cache_key({http_renderer_identity(r, config), book.identity}));
  if (conditional != OK || r->header_only) return conditional;

  const std::string id = entry != nullptr ? entry->id : topic->id;
  const std::string title = entry != nullptr ? entry->title : topic->title;

  const auto options = render_options(r, book, base, topic_id);
  // Both render the same topic from the same IR; the document form is the
  // way in for a topic the contents page never listed.
  const auto html = entry != nullptr
                        ? entry->html_fragment(options)
                        : book.document->topic_html_fragment(id, options);

  ap_set_content_type(r, "text/html; charset=utf-8");
  emit_head(r, book, base, title, config);
  emit_toolbar(r, book, base, id, config);
  ap_rputs("<div class=\"geist-shell\">\n", r);
  emit_toc(r, book, base, id);
  ap_rputs("<main class=\"geist-main\">\n<div class=\"geist-book\">\n", r);
  ap_rprintf(r,
             "<h1 class=\"geist-topic-head\">"
             "<span class=\"geist-topic-id\">%s</span>%s</h1>\n",
             esc(r, id), esc(r, title));
  if (!write_response(r, html.data(), html.size())) {
    return HTTP_INTERNAL_SERVER_ERROR;
  }
  ap_rputs("</div>\n</main>\n</div>\n", r);
  emit_tail(r, base, config);
  return OK;
}

// A stored object. An IBM proprietary format is rendered to PNG; anything the
// book stores with a real media type -- the v1.4 web formats -- is served
// exactly as stored, under the type the file itself states.
int serve_object(request_rec* r, Book& book, const std::string& object_id) {
  const auto& resources = book.document->resources();
  const auto found =
      std::find_if(resources.begin(), resources.end(),
                   [&](const geist::ResourceEntry& entry) {
                     return entry.id == object_id;
                   });
  if (found == resources.end()) {
    return HTTP_NOT_FOUND;
  }

  const bool stored_web_format =
      found->stored_format.find('/') != std::string::npos;
  const std::string content_type =
      stored_web_format ? found->stored_format : "image/png";
  ap_set_content_type(r, apr_pstrdup(r->pool, content_type.c_str()));
  if (stored_web_format) {
    ap_set_content_length(r, static_cast<apr_off_t>(found->size));
  }
  const int conditional = http_cache_conditions(r,
      http_cache_key({http_renderer_identity(r, config_for(r)), book.identity}));
  if (conditional != OK || r->header_only) return conditional;

  std::vector<std::uint8_t> bytes;
  try {
    if (stored_web_format) {
      // Already a web format: pass it through untouched.
      bytes = book.document->read_resource_data(object_id);
    } else {
      bytes = book.document->read_resource_png(object_id);
    }
  } catch (const std::exception& error) {
    ap_log_rerror(APLOG_MARK, APLOG_INFO, 0, r,
                  "mod_geist: object %s (%s) cannot be served: %s",
                  object_id.c_str(), found->stored_format.c_str(),
                  error.what());
    return HTTP_NOT_FOUND;
  }
  if (bytes.empty()) {
    return HTTP_NOT_FOUND;
  }

  ap_set_content_length(r, static_cast<apr_off_t>(bytes.size()));
  return write_response(r, bytes.data(), bytes.size())
             ? OK
             : HTTP_INTERNAL_SERVER_ERROR;
}

int serve_download(request_rec* r, DirConfig* config) {
  if (!download_allowed(config)) {
    return HTTP_FORBIDDEN;
  }

  apr_file_t* file = nullptr;
  if (apr_file_open(&file, r->filename, APR_READ | APR_BINARY, APR_OS_DEFAULT,
                    r->pool) != APR_SUCCESS) {
    return HTTP_NOT_FOUND;
  }
  apr_finfo_t info{};
  const auto status = apr_file_info_get(&info,
      APR_FINFO_MIN | APR_FINFO_CTIME | APR_FINFO_IDENT, file);
  if ((status != APR_SUCCESS && status != APR_INCOMPLETE) ||
      (info.valid & APR_FINFO_MIN) != APR_FINFO_MIN) {
    apr_file_close(file);
    return HTTP_NOT_FOUND;
  }

  const char* slash = std::strrchr(r->filename, '/');
  const char* name = slash != nullptr ? slash + 1 : r->filename;

  ap_set_content_type(r, "application/octet-stream");
  ap_set_content_length(r, info.size);
  apr_table_setn(r->headers_out, "Content-Disposition",
                 apr_psprintf(r->pool, "attachment; filename=\"%s\"", name));

  ap_update_mtime(r, info.mtime);
  ap_set_last_modified(r);
  const int conditional = http_cache_conditions(r,
      http_cache_key({"boo-download", http_file_identity(info)}),
      book_cache_policy, true);
  if (conditional != OK || r->header_only) {
    apr_file_close(file);
    return conditional;
  }

  apr_size_t sent = 0;
  ap_send_fd(file, r, 0, info.size, &sent);
  apr_file_close(file);
  return OK;
}

int serve_asset(request_rec* r, const std::string& name) {
  for (std::size_t i = 0; i < geist_httpd::kEmbeddedAssetCount; ++i) {
    const auto& asset = geist_httpd::kEmbeddedAssets[i];
    if (name != asset.name) {
      continue;
    }
    ap_set_content_type(r, asset.content_type);
    ap_set_content_length(r, static_cast<apr_off_t>(asset.size));
    const int conditional = http_cache_conditions(r,
        http_cache_key({asset.name, asset.content_type, asset.fingerprint}));
    if (conditional != OK || r->header_only) return conditional;
    return write_response(r, asset.data, asset.size)
               ? OK
               : HTTP_INTERNAL_SERVER_ERROR;
  }
  return HTTP_NOT_FOUND;
}

// ---------------------------------------------------------------------------
// Shelf
// ---------------------------------------------------------------------------

// The shelf's own chrome. The token names and values are geist.css's, so a
// shelf and the books it links to look like one thing in both themes.
constexpr const char* kShelfStyle = R"CSS(
:root {
  --bg: #ffffff; --bg-soft: #f6f7f9; --bg-sunken: #eef0f3;
  --fg: #1b1f24; --fg-muted: #5b636d; --border: #d8dce1;
  --accent: #0b5fa5; --accent-soft: #e7f0f9;
}
@media (prefers-color-scheme: dark) {
  :root:not([data-theme="light"]) {
    --bg: #16191d; --bg-soft: #1d2126; --bg-sunken: #23282e;
    --fg: #e6e9ed; --fg-muted: #9aa3ad; --border: #333a42;
    --accent: #6cb6ff; --accent-soft: #1b2b3a;
  }
}
:root[data-theme="dark"] {
  --bg: #16191d; --bg-soft: #1d2126; --bg-sunken: #23282e;
  --fg: #e6e9ed; --fg-muted: #9aa3ad; --border: #333a42;
  --accent: #6cb6ff; --accent-soft: #1b2b3a;
}
* { box-sizing: border-box; }
body {
  margin: 0 auto; max-width: 72rem; padding: 0 1.25rem 3rem;
  background: var(--bg); color: var(--fg);
  font: 16px/1.55 system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
}
a { color: var(--accent); }
.geist-shelf-head { padding: 1.75rem 0 1rem; }
.geist-shelf-head h1 { margin: 0; font-size: 1.5rem; }
.geist-shelf-head p { margin: .35rem 0 0; color: var(--fg-muted);
  font-size: .875rem; }
.geist-shelf-filter { margin: 0 0 1rem; }
.geist-shelf-filter input {
  width: 100%; padding: .55rem .75rem; font: inherit; color: var(--fg);
  background: var(--bg-soft); border: 1px solid var(--border);
  border-radius: .375rem;
}
.geist-shelf { width: 100%; border-collapse: collapse; font-size: .9375rem; }
.geist-shelf th, .geist-shelf td {
  text-align: left; padding: .5rem .75rem;
  border-bottom: 1px solid var(--border); vertical-align: top;
}
.geist-shelf thead th {
  position: sticky; top: 0; background: var(--bg-sunken);
  font-size: .8125rem; text-transform: uppercase;
  letter-spacing: .04em; color: var(--fg-muted);
}
.geist-shelf tbody tr:hover { background: var(--accent-soft); }
.geist-shelf-file, .geist-shelf-size {
  font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-size: .875rem; color: var(--fg-muted); white-space: nowrap;
}
.geist-shelf-size { text-align: right; }
.geist-shelf-footer {
  display: block; padding: 1.25rem 0 0; color: var(--fg-muted);
  font-size: .8125rem; text-align: right;
}
.geist-shelf-error, .geist-shelf-degraded {
  margin-left: .5rem; padding: .05rem .4rem; border-radius: .25rem;
  background: var(--bg-sunken); color: var(--fg-muted); font-size: .75rem;
}
@media (max-width: 40rem) {
  .geist-shelf thead { display: none; }
  .geist-shelf tr { display: block; padding: .5rem 0;
    border-bottom: 1px solid var(--border); }
  .geist-shelf td { display: block; border: 0; padding: .1rem .25rem; }
}
)CSS";

// Client-side filtering over the rendered table.
constexpr const char* kShelfScript = R"JS(<script>
(function () {
  var box = document.getElementById('geist-filter');
  if (!box) return;
  var rows = Array.prototype.slice.call(
    document.querySelectorAll('.geist-shelf tbody tr'));
  var keys = rows.map(function (row) { return row.textContent.toLowerCase(); });
  box.addEventListener('input', function () {
    var needle = box.value.toLowerCase().trim();
    for (var i = 0; i < rows.length; i++) {
      rows[i].hidden = needle !== '' && keys[i].indexOf(needle) === -1;
    }
  });
})();
</script>
)JS";


// Escapes for HTML text and quoted attributes. The shelf is built into a
// cached string rather than written straight out, so it escapes without a
// request pool of its own.
std::string html_escape(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  for (const char c : value) {
    switch (c) {
    case '&': out += "&amp;"; break;
    case '<': out += "&lt;"; break;
    case '>': out += "&gt;"; break;
    case '"': out += "&quot;"; break;
    case '\'': out += "&#39;"; break;
    default: out.push_back(c);
    }
  }
  return out;
}

// What the directory looks like right now, as one comparable string.
//
// It digests every file's name, mtime and size, not summary statistics over
// them.  A count with the newest mtime and the total size looks sufficient
// and is not: restoring a book from a backup with `cp -p` moves its mtime
// *backwards*, and renaming one moves no timestamp at all, so both leave
// every one of those three numbers untouched while the shelf is now wrong.
//
// It is derived from what is on disk and never from a counter this process
// keeps, because each httpd child holds its own cache: a process-local serial
// would make two children emit different ETags for identical bytes and set
// any proxy in front of them thrashing.
std::string shelf_signature(std::vector<ShelfFile> files,
                            const apr_finfo_t* title_file) {
  std::sort(files.begin(), files.end(),
            [](const ShelfFile& a, const ShelfFile& b) {
              return a.name < b.name;
            });

  std::uint64_t digest = 1469598103934665603ULL; // FNV-1a
  const auto fold = [&digest](const void* data, std::size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
      digest = (digest ^ bytes[i]) * 1099511628211ULL;
    }
  };

  for (const auto& file : files) {
    fold(file.name.data(), file.name.size());
    fold(&file.mtime, sizeof(file.mtime));
    fold(&file.size, sizeof(file.size));
    fold(&file.stamp.ctime, sizeof(file.stamp.ctime));
    fold(&file.stamp.device, sizeof(file.stamp.device));
    fold(&file.stamp.inode, sizeof(file.stamp.inode));
  }
  // The shelf's name is part of the shelf: renaming it must rebuild the page
  // and change the ETag, exactly as adding a book does.
  if (title_file != nullptr) {
    fold(&title_file->mtime, sizeof(title_file->mtime));
    fold(&title_file->size, sizeof(title_file->size));
  }

  char hex[32];
  const int written = std::snprintf(hex, sizeof(hex), "%zu-%016llx",
                                    files.size(),
                                    static_cast<unsigned long long>(digest));
  return std::string(hex, written > 0 ? static_cast<std::size_t>(written) : 0);
}

// The shelf page. Self-contained: the module's book stylesheet is served from
// a book's own URL, and a directory has no book to hang that route off, so
// the little CSS this page needs travels with it.
std::string render_shelf(request_rec* r, const std::string& heading,
                         std::vector<ShelfEntry> entries,
                         DirConfig* config) {
  std::sort(entries.begin(), entries.end(),
            [](const ShelfEntry& a, const ShelfEntry& b) {
              const auto fold = [](const std::string& value) {
                std::string lower(value);
                std::transform(lower.begin(), lower.end(), lower.begin(),
                               [](unsigned char c) { return std::tolower(c); });
                return lower;
              };
              const auto left = fold(a.title);
              const auto right = fold(b.title);
              if (left != right) {
                return left < right;
              }
              return a.filename < b.filename; // stable for equal titles
            });

  std::string out;
  out.reserve(4096 + entries.size() * 512);
  out += "<!doctype html>\n<html lang=\"en\"";
  out += theme_attribute(config);
  out += ">\n<head>\n<meta charset=\"utf-8\">\n";
  out += "<meta name=\"viewport\" content=\"width=device-width, "
         "initial-scale=1\">\n<title>";
  out += html_escape(heading);
  out += "</title>\n<style>\n";
  out += kShelfStyle;
  out += "</style>\n</head>\n<body>\n";

  out += "<header class=\"geist-shelf-head\"><h1>";
  out += html_escape(heading);
  out += "</h1><p>";
  out += std::to_string(entries.size());
  out += entries.size() == 1 ? " book" : " books";
  out += "</p></header>\n";

  // Filtering is done here rather than server-side: BookServer offers a
  // find-by-title box, libgeist exposes no search index, and a table already
  // in the browser can be filtered without asking the server anything.
  out += "<div class=\"geist-shelf-filter\">"
         "<input type=\"search\" id=\"geist-filter\" "
         "placeholder=\"Filter by title, file name or document number\" "
         "aria-label=\"Filter books\"></div>\n";

  out += "<table class=\"geist-shelf\">\n<thead><tr>"
         "<th scope=\"col\">Book title</th>"
         "<th scope=\"col\">File</th>"
         "<th scope=\"col\">Document number</th>"
         "<th scope=\"col\">Built</th>"
         "<th scope=\"col\" class=\"geist-shelf-size\">Size</th>"
         "</tr></thead>\n<tbody>\n";

  for (const auto& entry : entries) {
    const std::string href =
        std::string(ap_escape_path_segment(r->pool, entry.filename.c_str()));
    out += entry.readable ? "<tr>" : "<tr class=\"geist-shelf-broken\">";
    out += "<td><a href=\"";
    out += href;
    out += "\">";
    out += html_escape(entry.title);
    out += "</a>";
    if (!entry.readable) {
      out += "<span class=\"geist-shelf-error\" title=\"This file is not a "
             "readable BOO book; see the server log\">unreadable</span>";
    } else if (entry.degraded) {
      out += "<span class=\"geist-shelf-degraded\" title=\"The book opens, "
             "but parts of it are missing from the file; see the book "
             "page\">degraded</span>";
    }
    out += "</td><td class=\"geist-shelf-file\">";
    out += html_escape(entry.filename);
    out += "</td><td>";
    out += html_escape(entry.document_number);
    out += "</td><td>";
    out += html_escape(entry.built);
    out += "</td><td class=\"geist-shelf-size\">";
    out += std::to_string((entry.size + 1023) / 1024);
    out += " KB</td></tr>\n";
  }

  out += "</tbody>\n</table>\n";
  const bool show_api = config != nullptr && config->api == Tri::on;
  const bool show_mcp = config != nullptr && config->mcp == Tri::on;
  if (show_api || show_mcp || !version_hidden(config)) {
    out += "<footer class=\"geist-shelf-footer\">";
    if (show_api) {
      out += "<a href=\".geist/openapi.json\">API</a>";
    }
    if (show_mcp) {
      if (show_api) out += " &middot; ";
      out += "<a href=\".geist/mcp/setup\">MCP</a>";
    }
    if (!version_hidden(config)) {
      if (show_api || show_mcp) out += " &middot; ";
      out += html_escape(version_string());
    }
    out += "</footer>\n";
  }
  out += kShelfScript;
  out += "</body>\n</html>\n";
  return out;
}

// ---------------------------------------------------------------------------
// Handler
// ---------------------------------------------------------------------------

struct MachineRoute {
  std::string directory;
  std::string path;
};

std::optional<MachineRoute> machine_route(request_rec* r) {
  if (r->filename == nullptr || r->uri == nullptr) {
    return std::nullopt;
  }
  const std::string filename(r->filename);
  const std::string uri(r->uri);
  const auto file_marker = filename.rfind("/.geist");
  const auto uri_marker = uri.rfind("/.geist");
  if (file_marker == std::string::npos || uri_marker == std::string::npos ||
      (file_marker + 7 != filename.size() &&
       filename[file_marker + 7] != '/') ||
      (uri_marker + 7 != uri.size() && uri[uri_marker + 7] != '/')) {
    return std::nullopt;
  }
  if (file_marker == 0) {
    return std::nullopt;
  }
  return MachineRoute{filename.substr(0, file_marker),
                      uri.substr(uri_marker)};
}

bool machine_path(const std::string& path) {
  return path == "/.geist/openapi.json" ||
         path == "/.geist/api/v1" ||
         path.rfind("/.geist/api/v1/", 0) == 0 ||
         path == "/.geist/mcp" ||
         path == "/.geist/mcp/setup" ||
         path == "/.geist/mcp/setup.js";
}

std::string shell_quote(const std::string& value) {
  std::string out("'");
  for (const char c : value) {
    if (c == '\'') {
      out += "'\\''";
    } else {
      out.push_back(c);
    }
  }
  out += '\'';
  return out;
}

// The MCP setup page names the endpoint as an absolute URL, which the server
// can only build from what Apache sees. Behind a TLS-terminating proxy that is
// plain http and perhaps an internal host, so every URL here also carries the
// path alone, in data-geist-endpoint, and mcp-setup.js respells it on the
// origin the browser loaded the page from. The server's URL stays as the
// no-JavaScript fallback. data-geist-quote says how the surrounding snippet
// spells it: as a shell word or a JSON string.
std::string mcp_setup_page(request_rec* r) {
  std::string endpoint_path(r->uri != nullptr ? r->uri : "");
  constexpr std::string_view suffix = "/setup";
  if (endpoint_path.size() >= suffix.size()) {
    endpoint_path.resize(endpoint_path.size() - suffix.size());
  }
  // r->uri is decoded; a URL handed to a client is not.
  const char* escaped_path = ap_os_escape_path(r->pool, endpoint_path.c_str(), 1);
  const std::string path = escaped_path != nullptr ? escaped_path : endpoint_path;
  const char* absolute = ap_construct_url(r->pool, path.c_str(), r);
  const std::string endpoint = absolute != nullptr ? absolute : path;

  std::string script = path + "/setup.js";
  for (const auto& asset : geist_httpd::kEmbeddedAssets) {
    if (std::string_view(asset.name) == "mcp-setup.js") {
      script += std::string("?v=") + asset.fingerprint;
    }
  }

  const std::string marker = "data-geist-endpoint=\"" + html_escape(path) + "\"";
  const auto url = [&](const char* quote, const std::string& text) {
    std::string out = "<span " + marker;
    if (quote != nullptr) {
      out += std::string(" data-geist-quote=\"") + quote + "\"";
    }
    out += ">" + html_escape(text) + "</span>";
    return out;
  };
  const std::string shell_url = url("shell", shell_quote(endpoint));

  std::string out;
  out += "<!doctype html>\n<html lang=\"en\"><head>"
         "<meta charset=\"utf-8\">"
         "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
         "<title>MCP setup</title></head><body><main>\n"
         "<h1>MCP</h1>\n<p><code><a ";
  out += marker;
  out += " data-geist-attrs=\"href\" href=\"";
  out += html_escape(endpoint);
  out += "\">";
  out += html_escape(endpoint);
  out += "</a></code></p>\n<h2>Codex</h2>\n"
         "<pre><code>codex mcp add geist --url ";
  out += shell_url;
  out += "</code></pre>\n<h2>Claude Code</h2>\n"
         "<pre><code>claude mcp add --transport http geist ";
  out += shell_url;
  out += "</code></pre>\n<h2>Project configuration (.mcp.json)</h2>\n"
         "<pre><code>{\n  \"mcpServers\": {\n    \"geist\": {\n"
         "      \"type\": \"http\",\n      \"url\": ";
  out += url("json", machine::write_json(machine::JsonValue(endpoint)));
  out += "\n    }\n  }\n}</code></pre>\n</main>\n<script src=\"";
  out += html_escape(script);
  out += "\"></script>\n</body></html>\n";
  return out;
}

int write_machine_response(
    request_rec* r, int status, const std::string& content_type,
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& headers = {}) {
  r->status = status == OK ? HTTP_OK : status;
  if (!content_type.empty()) {
    ap_set_content_type(r, apr_pstrdup(r->pool, content_type.c_str()));
  }
  bool has_content_length = false;
  for (const auto& header : headers) {
    apr_table_set(r->headers_out, header.first.c_str(), header.second.c_str());
    if (strcasecmp(header.first.c_str(), "Content-Length") == 0) {
      has_content_length = true;
    }
  }
  apr_table_setn(r->headers_out, "X-Content-Type-Options", "nosniff");
  apr_table_setn(r->headers_out, "Cache-Control", "private, no-store");
  if (!has_content_length) {
    ap_set_content_length(r, static_cast<apr_off_t>(body.size()));
  }
  if (!r->header_only && !body.empty() &&
      !write_response(r, body.data(), body.size())) {
    return HTTP_INTERNAL_SERVER_ERROR;
  }
  return OK;
}

bool same_origin(request_rec* r, const std::string& origin) {
  if (origin.empty() || origin == "null" || origin.find(',') != std::string::npos) {
    return false;
  }
  apr_uri_t parsed{};
  if (apr_uri_parse(r->pool, origin.c_str(), &parsed) != APR_SUCCESS ||
      parsed.scheme == nullptr || parsed.hostname == nullptr ||
      parsed.user != nullptr || parsed.password != nullptr ||
      parsed.path != nullptr || parsed.query != nullptr ||
      parsed.fragment != nullptr) {
    return false;
  }
  const char* request_scheme = ap_http_scheme(r);
  const char* request_host = ap_get_server_name(r);
  if (request_scheme == nullptr || request_host == nullptr ||
      strcasecmp(parsed.scheme, request_scheme) != 0 ||
      strcasecmp(parsed.hostname, request_host) != 0) {
    return false;
  }
  const auto default_port = [](const char* scheme) -> apr_port_t {
    if (scheme != nullptr && strcasecmp(scheme, "https") == 0) return 443;
    if (scheme != nullptr && strcasecmp(scheme, "http") == 0) return 80;
    return 0;
  };
  const apr_port_t origin_port =
      parsed.port != 0 ? parsed.port : default_port(parsed.scheme);
  return origin_port == ap_get_server_port(r);
}

std::string read_request_body(request_rec* r) {
  if (ap_setup_client_block(r, REQUEST_CHUNKED_DECHUNK) != OK) {
    throw std::runtime_error("cannot read request body");
  }
  std::string body;
  if (!ap_should_client_block(r)) {
    return body;
  }
  if (r->remaining > static_cast<apr_off_t>(mcp::max_request_bytes)) {
    r->connection->keepalive = AP_CONN_CLOSE;
    return std::string(mcp::max_request_bytes + 1, ' ');
  }
  char buffer[16384];
  while (true) {
    const long count = ap_get_client_block(r, buffer, sizeof(buffer));
    if (count < 0) {
      throw std::runtime_error("cannot read request body");
    }
    if (count == 0) {
      break;
    }
    body.append(buffer, static_cast<std::size_t>(count));
    if (body.size() > mcp::max_request_bytes) {
      r->connection->keepalive = AP_CONN_CLOSE;
      break;
    }
  }
  return body;
}

int geist_machine_handler(request_rec* r) {
  const auto target = machine_route(r);
  if (!target || !machine_path(target->path)) {
    return DECLINED;
  }
  DirConfig* config = config_for(r);
  if (config == nullptr || config->index != Tri::on) {
    return DECLINED;
  }

  const bool is_mcp = target->path == "/.geist/mcp" ||
                      target->path == "/.geist/mcp/setup" ||
                      target->path == "/.geist/mcp/setup.js";
  const bool is_api = !is_mcp;
  if ((is_mcp && config->mcp != Tri::on) ||
      (is_api && config->api != Tri::on)) {
    return DECLINED;
  }

  try {
    if (target->path == "/.geist/mcp/setup.js") {
      if (r->method_number != M_GET) {
        return write_machine_response(
            r, HTTP_METHOD_NOT_ALLOWED, "application/javascript; charset=utf-8",
            "", {{"Allow", "GET, HEAD"}});
      }
      return serve_asset(r, "mcp-setup.js");
    }

    if (target->path == "/.geist/mcp/setup") {
      if (r->method_number != M_GET) {
        return write_machine_response(
            r, HTTP_METHOD_NOT_ALLOWED, "text/html; charset=utf-8", "",
            {{"Allow", "GET, HEAD"}});
      }
      return write_machine_response(r, OK, "text/html; charset=utf-8",
                                    mcp_setup_page(r));
    }

    if (target->path == "/.geist/openapi.json") {
      if (r->method_number != M_GET) {
        return write_machine_response(
            r, HTTP_METHOD_NOT_ALLOWED, "application/problem+json", "",
            {{"Allow", "GET, HEAD"}});
      }
      const auto document = rest::openapi_document();
      return write_machine_response(
          r, OK, std::string(rest::openapi_media_type),
          std::string(document.data(), document.size()));
    }

    if (is_api) {
      auto catalog = shelf_catalog(r, target->directory);
      const rest::Request request{
          r->method != nullptr ? r->method : "", target->path,
          r->args != nullptr ? r->args : ""};
      const auto response = rest::route(request, catalog,
                                        config->mcp == Tri::on);
      return write_machine_response(r, response.status, response.content_type,
                                    response.body, response.headers);
    }

    const char* origin_header = apr_table_get(r->headers_in, "Origin");
    const std::optional<std::string> origin =
        origin_header != nullptr
            ? std::optional<std::string>(origin_header)
            : std::nullopt;
    mcp::Request request;
    request.method = r->method != nullptr ? r->method : "";
    const char* content_type = apr_table_get(r->headers_in, "Content-Type");
    const char* accept = apr_table_get(r->headers_in, "Accept");
    const char* protocol =
        apr_table_get(r->headers_in, "MCP-Protocol-Version");
    const char* method = apr_table_get(r->headers_in, "Mcp-Method");
    const char* name = apr_table_get(r->headers_in, "Mcp-Name");
    request.content_type = content_type != nullptr ? content_type : "";
    request.accept = accept != nullptr ? accept : "";
    request.origin = origin;
    request.origin_valid = !origin || same_origin(r, *origin);
    if (!request.origin_valid) {
      return write_machine_response(r, HTTP_FORBIDDEN, "", "");
    }
    const char* content_encoding =
        apr_table_get(r->headers_in, "Content-Encoding");
    request.content_encoding =
        content_encoding != nullptr ? content_encoding : "";
    if (protocol != nullptr) request.protocol_version = protocol;
    if (method != nullptr) request.mcp_method = method;
    if (name != nullptr) request.mcp_name = name;
    if (r->method_number == M_POST) {
      request.body = read_request_body(r);
    }
    auto catalog = shelf_catalog(r, target->directory);
    const auto response = mcp::handle(request, catalog);
    std::vector<std::pair<std::string, std::string>> headers;
    if (!response.allow.empty()) headers.emplace_back("Allow", response.allow);
    return write_machine_response(r, response.status, response.content_type,
                                  response.body, headers);
  } catch (const std::exception& error) {
    ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r,
                  "mod_geist: machine request failed: %s", error.what());
    return write_machine_response(r, HTTP_INTERNAL_SERVER_ERROR,
                                  "application/problem+json", "");
  }
}

// The handler name the shipped configuration binds to .boo files. An
// explicit SetHandler/AddHandler wins; otherwise a .boo file is recognised by
// its own name, so the module still works with no configuration at all.
constexpr const char* kHandlerName = "geist-book";

int geist_handler(request_rec* r) {
  // Every C++ operation is covered: an exception unwinding into httpd's C
  // frames is undefined behaviour and would take the worker with it.
  try {
    const bool named =
        r->handler != nullptr && std::strcmp(r->handler, kHandlerName) == 0;
    if (!named && !ends_with_boo(r->filename)) {
      return DECLINED;
    }
    if (r->method_number != M_GET) {
      return HTTP_METHOD_NOT_ALLOWED;
    }

    auto book = open_book(r);
    if (book == nullptr) {
      return DECLINED; // Not a book we can serve; let the core have it.
    }

    DirConfig* config = config_for(r);
    const std::string base = base_uri(r);
    std::string info(r->path_info != nullptr ? r->path_info : "");
    while (!info.empty() && info.back() == '/') {
      info.pop_back();
    }

    if (info.empty()) {
      return serve_index(r, *book, base, config);
    }
    const auto second = info.find('/', 1);
    const std::string kind = info.substr(1, second - 1);
    const std::string rest =
        second == std::string::npos ? std::string() : info.substr(second + 1);

    if (kind == "topic" && !rest.empty()) {
      return serve_topic(r, *book, base, url_decode(rest), config);
    }
    if (kind == "object" && !rest.empty()) {
      return serve_object(r, *book, url_decode(rest));
    }
    if (kind == "asset" && !rest.empty()) {
      return serve_asset(r, rest);
    }
    if (kind == "download" && rest.empty()) {
      return serve_download(r, config);
    }
    return HTTP_NOT_FOUND;
  } catch (const std::exception& error) {
    ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r, "mod_geist: %s", error.what());
    return HTTP_INTERNAL_SERVER_ERROR;
  } catch (...) {
    ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r, "mod_geist: unknown error");
    return HTTP_INTERNAL_SERVER_ERROR;
  }
}

// The shelf handler.
//
// It runs on a directory request, between mod_dir and mod_autoindex, so the
// precedence is the one an operator already expects: a real DirectoryIndex
// file wins, then the shelf, then autoindex. Running *before* mod_autoindex
// also matters because autoindex answers 403 rather than declining when
// `Options -Indexes` is set, which would hide the shelf behind a permission
// error it has nothing to do with.
int geist_dir_handler(request_rec* r) {
  if (r->handler == nullptr ||
      std::strcmp(r->handler, DIR_MAGIC_TYPE) != 0) {
    return DECLINED;
  }
  DirConfig* config = config_for(r);
  if (config == nullptr || config->index != Tri::on) {
    return DECLINED;
  }
  if (r->method_number != M_GET) {
    return DECLINED; // not ours to refuse; let the core answer it
  }
  if (r->filename == nullptr) {
    return DECLINED;
  }

  try {
    std::string directory(r->filename);
    while (directory.size() > 1 && directory.back() == '/') {
      directory.pop_back();
    }

    const auto files = scan_shelf(r->pool, directory.c_str());
    if (files.empty()) {
      // Nothing to add, so add nothing: a directory with no books is left to
      // DirectoryIndex and mod_autoindex exactly as it was before the shelf
      // was switched on. An empty shelf here would hide whatever else the
      // directory holds behind a page saying there is nothing in it.
      return DECLINED;
    }
    apr_finfo_t title_info;
    const bool has_title =
        apr_stat(&title_info, (directory + "/.title").c_str(), APR_FINFO_MIN,
                 r->pool) == APR_SUCCESS &&
        title_info.filetype == APR_REG;

    const auto heading = shelf_heading(
        directory, r->uri != nullptr ? r->uri : "/", config);
    const auto signature = http_cache_key({
        shelf_signature(files, has_title ? &title_info : nullptr),
        http_renderer_identity(r, config), heading});

    std::shared_ptr<Shelf> shelf;
    {
      std::lock_guard<std::mutex> guard(shelf_mutex());
      const auto found = shelf_cache().find(directory);
      if (found != shelf_cache().end() &&
          found->second->signature == signature) {
        shelf = found->second;
      }
    }

    if (shelf == nullptr) {
      // One rebuild, not one per concurrent request: whoever loses the race
      // finds the finished shelf on the re-check below.
      std::lock_guard<std::mutex> build(shelf_build_mutex());
      {
        std::lock_guard<std::mutex> guard(shelf_mutex());
        const auto found = shelf_cache().find(directory);
        if (found != shelf_cache().end() &&
            found->second->signature == signature) {
          shelf = found->second;
        }
      }
      if (shelf == nullptr) {
        auto built = std::make_shared<Shelf>();
        built->signature = signature;

        built->html =
            render_shelf(r, heading, shelf_entries(r->server, r->pool, directory,
                static_cast<ServerConfig*>(ap_get_module_config(
                    r->server->module_config, &geist_module))->cache_dir, files), config);
        forget_missing(directory, files);

        std::lock_guard<std::mutex> guard(shelf_mutex());
        shelf_cache()[directory] = built;
        shelf = built;
      }
    }

    ap_set_content_type(r, "text/html; charset=utf-8");
    // The shelf puts every book in a collection one hop from a single URL,
    // which is exactly the shape a crawler follows; and a crawl is expensive
    // here because serving any topic builds that book's whole link map. An
    // operator who does want the shelf indexed can drop this header with
    // mod_headers.
    apr_table_setn(r->headers_out, "X-Robots-Tag", "noindex, nofollow");
    const int conditional = http_cache_conditions(r, shelf->signature,
                                                  shelf_cache_policy);
    if (conditional != OK) {
      return conditional;
    }
    ap_set_content_length(r, static_cast<apr_off_t>(shelf->html.size()));
    if (r->header_only) {
      return OK;
    }
    return write_response(r, shelf->html.data(), shelf->html.size())
               ? OK
               : HTTP_INTERNAL_SERVER_ERROR;
  } catch (const std::exception& error) {
    ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r, "mod_geist: shelf: %s",
                  error.what());
    return HTTP_INTERNAL_SERVER_ERROR;
  } catch (...) {
    ap_log_rerror(APLOG_MARK, APLOG_ERR, 0, r, "mod_geist: shelf: unknown");
    return HTTP_INTERNAL_SERVER_ERROR;
  }
}

// Says which build is loaded, once, at startup.
//
// A module that reports only its release version cannot tell you whether the
// last build was actually installed -- forgetting that is easy, and the
// symptom is an unknown-directive error that looks like a configuration
// problem. The revision is `git describe`, so a development build is
// distinguishable from a release and a dirty tree from a clean one.
int geist_post_config(apr_pool_t* pool, apr_pool_t*, apr_pool_t*,
                      server_rec* s) {
  // httpd parses its configuration twice at startup, so this runs twice.
  // Logging on the second pass only keeps one line in the log; the marker
  // lives in the process pool, which outlives both passes.
  void* seen = nullptr;
  const char* key = "mod_geist_post_config";
  apr_pool_userdata_get(&seen, key, s->process->pool);
  if (seen == nullptr) {
    apr_pool_userdata_set(reinterpret_cast<const void*>(1), key,
                          apr_pool_cleanup_null, s->process->pool);
    return OK;
  }

  ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
               "mod_geist/%s (%s) loaded, libgeist/%s (%s)",
               GEIST_MODULE_VERSION, GEIST_MODULE_REVISION,
               geist::library_version(), geist::library_revision());

  // Announce the module in the Server header, as mod_php and mod_ssl do.
  //
  // This can only be decided once, here, because httpd assembles the version
  // string at startup -- so it follows HideVersion as set at server scope,
  // which is `s->lookup_defaults`: the per-directory configuration the
  // server itself starts from. A HideVersion inside a <Directory> still
  // removes the page footer, but cannot retract a header already built.
  //
  // ServerTokens Prod or Major suppresses every component anyway, httpd's
  // own included, so an operator who wants nothing said needs only that.
  auto* server_config =
      static_cast<DirConfig*>(ap_get_module_config(s->lookup_defaults,
                                                   &geist_module));
  if (!version_hidden(server_config)) {
    ap_add_version_component(pool, version_string().c_str());
  }

  // Only assign a shared generation here. Filesystem discovery and probing
  // run after fork in child_init, so neither delays server startup.
  const auto generation = std::to_string(apr_time_now());
  for (server_rec* server = s; server != nullptr; server = server->next) {
    auto* config = static_cast<ServerConfig*>(
        ap_get_module_config(server->module_config, &geist_module));
    config->generation = apr_pstrdup(pool, generation.c_str());
  }
  return OK;
}

// Core refuses trailing path info for a plain file unless a handler claims
// it, which would make /packet.boo/topic/1.0 a 404 before we ever ran.
int geist_fixups(request_rec* r) {
  const bool named =
      r->handler != nullptr && std::strcmp(r->handler, kHandlerName) == 0;
  if (named || ends_with_boo(r->filename)) {
    r->used_path_info = AP_REQ_ACCEPT_PATH_INFO;
  }
  return DECLINED;
}

// ---------------------------------------------------------------------------
// Module plumbing
// ---------------------------------------------------------------------------

void* create_server_config(apr_pool_t* pool, server_rec*) {
  auto* config =
      static_cast<ServerConfig*>(apr_pcalloc(pool, sizeof(ServerConfig)));
  config->preload = apr_array_make(pool, 2, sizeof(const char*));
  return config;
}

void* merge_server_config(apr_pool_t* pool, void* base_config,
                          void* add_config) {
  auto* base = static_cast<ServerConfig*>(base_config);
  auto* add = static_cast<ServerConfig*>(add_config);
  auto* merged =
      static_cast<ServerConfig*>(apr_pcalloc(pool, sizeof(ServerConfig)));
  // A vhost adds to what the main server asked for rather than replacing it:
  // preloading is a process-wide warm-up, not a per-vhost setting.
  merged->preload = apr_array_append(pool, base->preload, add->preload);
  merged->cache_dir = add->cache_dir != nullptr ? add->cache_dir : base->cache_dir;
  return merged;
}

void* create_dir_config(apr_pool_t* pool, char*) {
  return apr_pcalloc(pool, sizeof(DirConfig));
}

void* merge_dir_config(apr_pool_t* pool, void* base_config, void* add_config) {
  auto* base = static_cast<DirConfig*>(base_config);
  auto* add = static_cast<DirConfig*>(add_config);
  auto* merged = static_cast<DirConfig*>(apr_pcalloc(pool, sizeof(DirConfig)));
  merged->download = add->download != Tri::unset ? add->download : base->download;
  merged->theme = add->theme != Theme::unset ? add->theme : base->theme;
  merged->index = add->index != Tri::unset ? add->index : base->index;
  merged->api = add->api != Tri::unset ? add->api : base->api;
  merged->mcp = add->mcp != Tri::unset ? add->mcp : base->mcp;
  merged->index_title =
      add->index_title != nullptr ? add->index_title : base->index_title;
  merged->hide_version = add->hide_version != Tri::unset ? add->hide_version
                                                         : base->hide_version;
  return merged;
}

const char* set_download(cmd_parms*, void* dir_config, const char* value) {
  auto* config = static_cast<DirConfig*>(dir_config);
  if (strcasecmp(value, "on") == 0) {
    config->download = Tri::on;
  } else if (strcasecmp(value, "off") == 0) {
    config->download = Tri::off;
  } else {
    return "GeistDownload takes On or Off";
  }
  return nullptr;
}

const char* set_theme(cmd_parms*, void* dir_config, const char* value) {
  auto* config = static_cast<DirConfig*>(dir_config);
  if (strcasecmp(value, "auto") == 0) {
    config->theme = Theme::automatic;
  } else if (strcasecmp(value, "light") == 0) {
    config->theme = Theme::light;
  } else if (strcasecmp(value, "dark") == 0) {
    config->theme = Theme::dark;
  } else {
    return "GeistTheme takes auto, light or dark";
  }
  return nullptr;
}

const char* set_index(cmd_parms*, void* dir_config, const char* value) {
  auto* config = static_cast<DirConfig*>(dir_config);
  if (strcasecmp(value, "on") == 0) {
    config->index = Tri::on;
  } else if (strcasecmp(value, "off") == 0) {
    config->index = Tri::off;
  } else {
    return "BooIndex takes On or Off";
  }
  return nullptr;
}

const char* set_api(cmd_parms*, void* dir_config, const char* value) {
  auto* config = static_cast<DirConfig*>(dir_config);
  if (strcasecmp(value, "on") == 0) {
    config->api = Tri::on;
  } else if (strcasecmp(value, "off") == 0) {
    config->api = Tri::off;
  } else {
    return "GeistAPI takes On or Off";
  }
  return nullptr;
}

const char* set_mcp(cmd_parms*, void* dir_config, const char* value) {
  auto* config = static_cast<DirConfig*>(dir_config);
  if (strcasecmp(value, "on") == 0) {
    config->mcp = Tri::on;
  } else if (strcasecmp(value, "off") == 0) {
    config->mcp = Tri::off;
  } else {
    return "GeistMCP takes On or Off";
  }
  return nullptr;
}

const char* set_cache_dir(cmd_parms* parms, void*, const char* value) {
  const char* error = ap_check_cmd_context(parms, NOT_IN_DIR_CONTEXT);
  if (error != nullptr) {
    return error;
  }
  const char* directory = ap_server_root_relative(parms->pool, value);
  if (value[0] == '\0' || directory == nullptr) {
    return "GeistCacheDir requires a valid directory path";
  }
  auto* config = static_cast<ServerConfig*>(
      ap_get_module_config(parms->server->module_config, &geist_module));
  std::string path(directory);
  while (path.size() > 1 && path.back() == '/') path.pop_back();
  config->cache_dir = apr_pstrdup(parms->pool, path.c_str());
  return nullptr;
}

const char* set_preload(cmd_parms* parms, void*, const char* value) {
  const char* error = ap_check_cmd_context(parms, NOT_IN_DIR_CONTEXT);
  if (error != nullptr) {
    return error;
  }
  auto* config = static_cast<ServerConfig*>(
      ap_get_module_config(parms->server->module_config, &geist_module));
  const char* directory = ap_server_root_relative(parms->pool, value);
  if (value[0] == '\0' || directory == nullptr)
    return "BooIndexPreload requires a valid directory path";
  *reinterpret_cast<const char**>(apr_array_push(config->preload)) = directory;
  return nullptr;
}

const char* set_hide_version(cmd_parms*, void* dir_config,
                             const char* value) {
  auto* config = static_cast<DirConfig*>(dir_config);
  if (strcasecmp(value, "on") == 0) {
    config->hide_version = Tri::on;
  } else if (strcasecmp(value, "off") == 0) {
    config->hide_version = Tri::off;
  } else {
    return "HideVersion takes On or Off";
  }
  return nullptr;
}

const char* set_index_title(cmd_parms* parms, void* dir_config,
                            const char* value) {
  auto* config = static_cast<DirConfig*>(dir_config);
  config->index_title = apr_pstrdup(parms->pool, value);
  return nullptr;
}

// OR_ALL settings also work in .htaccess wherever AllowOverride permits;
// cache storage and startup preloading require server configuration.
const command_rec geist_directives[] = {
    AP_INIT_TAKE1("GeistCacheDir", reinterpret_cast<cmd_func>(set_cache_dir),
                  nullptr, RSRC_CONF,
                  "Persistent cache directory; relative to ServerRoot. "
                  "Server configuration only"),
    AP_INIT_TAKE1("GeistDownload", reinterpret_cast<cmd_func>(set_download),
                  nullptr, OR_ALL,
                  "Offer the BOO file for download: On (default) or Off"),
    AP_INIT_TAKE1("BooIndex", reinterpret_cast<cmd_func>(set_index), nullptr,
                  OR_ALL,
                  "On to list the .boo books in a browsed directory; Off "
                  "(the default) to leave the directory to DirectoryIndex and "
                  "mod_autoindex"),
    AP_INIT_TAKE1("GeistAPI", reinterpret_cast<cmd_func>(set_api), nullptr,
                  OR_ALL,
                  "On to expose the read-only REST API and OpenAPI document "
                  "for a shelf with BooIndex On; Off by default"),
    AP_INIT_TAKE1("GeistMCP", reinterpret_cast<cmd_func>(set_mcp), nullptr,
                  OR_ALL,
                  "On to expose the read-only MCP endpoint for a shelf with "
                  "BooIndex On; Off by default"),
    AP_INIT_TAKE1("BooIndexTitle",
                  reinterpret_cast<cmd_func>(set_index_title), nullptr, OR_ALL,
                  "Heading for the book list; defaults to the directory name"),
    AP_INIT_TAKE1("BooIndexPreload",
                  reinterpret_cast<cmd_func>(set_preload), nullptr, RSRC_CONF,
                  "Deprecated: add a background walk root; BooIndex On now "
                  "warms directories automatically. Server configuration only"),
    AP_INIT_TAKE1("HideVersion",
                  reinterpret_cast<cmd_func>(set_hide_version), nullptr,
                  OR_ALL,
                  "On to say nothing about which version is running: no page "
                  "footer, and nothing added to the Server header. Off (the "
                  "default) reports mod_geist and libgeist"),
    AP_INIT_TAKE1("GeistTheme", reinterpret_cast<cmd_func>(set_theme), nullptr,
                  OR_ALL,
                  "Colour theme: auto (default), light or dark"),
    {nullptr, {nullptr}, nullptr, 0, RAW_ARGS, nullptr}};

void register_hooks(apr_pool_t*) {
  ap_hook_post_config(geist_post_config, nullptr, nullptr, APR_HOOK_MIDDLE);
  ap_hook_child_init(start_index_warming, nullptr, nullptr, APR_HOOK_LAST);
  ap_hook_fixups(geist_fixups, nullptr, nullptr, APR_HOOK_MIDDLE);
  ap_hook_handler(geist_machine_handler, nullptr, nullptr, APR_HOOK_FIRST);
  ap_hook_handler(geist_handler, nullptr, nullptr, APR_HOOK_MIDDLE);
  // Ordered explicitly rather than by LoadModule order: after mod_dir so a
  // real DirectoryIndex file still wins, and before mod_autoindex so that
  // `Options -Indexes` -- which autoindex answers with 403 rather than
  // declining -- cannot hide the shelf behind a permission error.
  static const char* const after_dir[] = {"mod_dir.c", nullptr};
  static const char* const before_autoindex[] = {"mod_autoindex.c", nullptr};
  ap_hook_handler(geist_dir_handler, after_dir, before_autoindex,
                  APR_HOOK_MIDDLE);
}

} // namespace

extern "C" module AP_MODULE_DECLARE_DATA geist_module = {
    STANDARD20_MODULE_STUFF,
    create_dir_config,
    merge_dir_config,
    create_server_config,
    merge_server_config,
    geist_directives,
    register_hooks};
