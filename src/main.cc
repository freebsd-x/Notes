// Notes.xapp — the user's notes.
//
// Left: a search over everything in them, the notes (pinned first, then the last changed),
// "+ New Note". Right: the one that's open: title, colour, pin, text of any practical length.
//
// There's nothing to save: what's typed is written a moment after the typing stops, when
// another note is opened and before the window closes. The compositor keeps the notes
// (com.freebsdx.Notes), so the app needs no files.

#include "xkit/widget.h"
#include "xkit/clock_text.h"
#include "xkit/application.h"
#include "xkit/translator.h"
#include "xkit/local_time.h"
#include "xkit/dialog.h"
#include "xkit/print.h"
#include "xkit/text_call.h"
#include "xkit/xbus_client.h"
#include "shared/personal_data.h"
#include "shared/protocol.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "shared/icons.h"

using namespace fbx::xkit;
using namespace fbx::shared;
using personal::Note;

namespace {

constexpr const char* kService = "com.freebsdx.Notes";
using Clock = std::chrono::steady_clock;
constexpr auto kPause = std::chrono::milliseconds(800);     // without typing, then it's saved
constexpr auto kLongest = std::chrono::seconds(4);          // typing on without one, it's saved as well
constexpr auto kAgain = std::chrono::seconds(5);            // after it couldn't be

struct ColorDef { float r, g, b; const char* name; };
constexpr ColorDef kColors[5] = {
    {0.32f, 0.32f, 0.32f, "Default"},
    {0.78f, 0.70f, 0.08f, "Yellow" },
    {0.18f, 0.62f, 0.28f, "Green"  },
    {0.14f, 0.44f, 0.84f, "Blue"   },
    {0.84f, 0.22f, 0.50f, "Pink"   },
};

std::string when(uint32_t ts) {
    const std::time_t t = ts;
    std::tm tm{};
    char buf[40] = "";
    if (ts && ::localtime_r(&t, &tm) && fbx::xkit::korean()) return fbx::xkit::localTime(tm, "", fbx::xkit::kYear | fbx::xkit::kMonthDay | fbx::xkit::kClock, XApplication::hour12());
    if (ts && ::localtime_r(&t, &tm)) std::strftime(buf, sizeof(buf), "%b %d, %Y  ", &tm);
    return buf[0] ? buf + fbx::xkit::clockText(tm.tm_hour * 60 + tm.tm_min, XApplication::hour12()) : "";
}

std::string counted(const std::string& text) {
    size_t n = 0;
    for (const char c : text) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    std::string s = std::to_string(n);
    for (size_t at = s.size(); at > 3;) s.insert(at -= 3, ",");
    return fbx::xkit::trf(n == 1 ? "{0} character" : "{0} characters", {s});
}

// A note being written, or still on its way to the disk after another was opened.
struct Doc {
    Note note;
    bool dirty = false, saving = false, failed = false, deleted = false;
    Clock::time_point changed{}, since{};              // the last change, and the first that isn't saved
};
using DocPtr = std::shared_ptr<Doc>;

class Notes {
public:
    std::shared_ptr<Widget> build() {
        auto root = std::make_shared<FlexRow>();
        root->setCrossAxisAlignment(CrossAxisAlignment::Stretch);   // fills the window
        root->addChild(buildLeft());

        right_ = std::make_shared<FlexColumn>();
        right_->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        right_->setFlexGrow(1.0f);
        right_->setBackgroundColor(ThemeRole::Background);
        root->addChild(right_);
        showNone();
        return root;
    }

    void start(XBusClient& xbus, const std::string& what) {
        XApplication::setTitle(fbx::xkit::tr("Notes"));
        const auto show = [this](const std::string& w) {            // "note:12"; "new" (the widgets board)
            if (w == "new") { open(std::make_shared<Doc>()); return; }
            if (w.starts_with("note:")) get(static_cast<uint32_t>(personal::intOr(std::string_view(w).substr(5), 1, UINT32_MAX, 0)));
        };
        XApplication::setOnOpen(show);
        show(what);
        XApplication::setOnShortcut([this](const InputMessage& e) {
            if (!Print::isShortcut(static_cast<int>(e.type_), e.value_a_, e.value_b_, static_cast<int>(e.modifiers_))) return false;
            print();
            return true;
        });
        XApplication::setOnFrame([this] { saveWhatsDue(); });
        xbus.OnBroadcast([this](const XBusMessage& m) {
            if (std::strcmp(m.service_name_, kService) != 0 || m.opcode_ != static_cast<uint32_t>(NotesOpcode::NoteChanged)) return;
            load();
            refreshOpen();
        });
        load();
    }

    // The window's to close: not before everything is saved.
    void close() {
        for (const DocPtr& d : unsaved()) save(d);
        closing_ = true;
        closeIfSaved();
    }

    // Ended from outside: what isn't saved is sent, with no one left to hear how it went. (One
    // that's being added has no number yet: sent again it would be there twice.)
    void ending() {
        for (const DocPtr& d : unsaved()) {
            if (d->saving && d->note.id) d->saving = false;
            save(d);
        }
    }

private:
    // ── The list ────────────────────────────────────────────────────────────
    std::shared_ptr<Widget> buildLeft() {
        auto left = std::make_shared<FlexColumn>();
        left->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        left->setFixedSize(240, 0.0f);
        left->setPadding(12);
        left->setGap(8);
        left->setBackgroundColor(ThemeRole::Surface);

        auto header = std::make_shared<TextWidget>(fbx::xkit::tr("Notes"), textSize(TextRole::Title));
        header->setFontWeight(700);
        header->setColor(ThemeRole::Text);
        left->addChild(header);

        auto search = std::make_shared<TextInputWidget>("");
        search->setPlaceholder(fbx::xkit::tr("Search…"));
        search->setFixedSize(0.0f, 30);
        search->setPadding(8);
        search->setBorderRadius(radius::control);
        search->setBackgroundColor(ThemeRole::Background);   // a field, set into the panel
        search->setOnChanged([this](const std::string& q) { words_ = q; load(); });
        left->addChild(search);

        list_ = std::make_shared<FlexColumn>();
        list_->setArrowKeys(true);
        list_->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        list_->setGap(3);
        auto scroll = std::make_shared<ScrollViewWidget>(list_);
        scroll->setFlexGrow(1.0f);
        left->addChild(scroll);

        auto add = std::make_shared<ButtonWidget>(fbx::xkit::tr("+ New Note"));
        add->setFixedSize(0.0f, 34);
        add->setBackgroundColor(ThemeRole::AccentFill);
        add->onClick([this] { open(std::make_shared<Doc>()); });
        left->addChild(add);
        return left;
    }

    void load() {
        NotesSearchRequest q{};
        personal::put(q.query_, words_);
        // (Answers come in order, so the last one is for what's typed now.)
        callWithText<NotesStatusResponse>(kService, NotesOpcode::ListAll, q, "", [this](const NotesStatusResponse& r, const std::string& text) {
            if (!r.success_) return;                         // (what's shown stays; NoteChanged comes when they can be read again)
            notes_.clear();
            for (const auto& f : personal::readRecords(text)) notes_.push_back(personal::noteFrom(f));
            showList();
        });
    }

    void showList() {
        list_->clearChildren();
        for (const Note& n : notes_) {
            auto row = std::make_shared<FlexRow>();
            row->setFixedSize(0.0f, 56);
            row->setPadding(8);
            row->setGap(8);
            row->setCrossAxisAlignment(CrossAxisAlignment::Center);
            row->setBackgroundColor(open_ && n.id == open_->note.id ? ThemeRole::AccentSubtle : ThemeRole::SurfaceRaised);
            row->setBorderRadius(radius::control);

            const auto& col = kColors[n.color];
            auto dot = std::make_shared<FlexRow>();
            dot->setFixedSize(6, 36);
            dot->setBackgroundColor(Color{col.r, col.g, col.b, 0.9f});
            row->addChild(dot);

            auto text = std::make_shared<FlexColumn>();
            text->setFlexGrow(1.0f);
            text->setGap(3);
            row->addChild(text);
            const std::string title = n.title.empty() ? fbx::xkit::tr("(untitled)") : n.title;
            auto title_w = std::make_shared<TextWidget>(n.pinned ? ICON_PIN " " + title : title, textSize(TextRole::Body));
            title_w->setFontWeight(n.pinned ? 600 : 400);
            title_w->setColor(ThemeRole::Text);
            text->addChild(title_w);
            if (!n.body.empty()) {
                auto line = std::make_shared<TextWidget>(n.body.size() > 50 ? personal::cut(n.body, 47) + "…" : n.body, textSize(TextRole::Caption));
                line->setColor(ThemeRole::TextSecondary);
                text->addChild(line);
            }
            auto b = std::make_shared<ButtonWidget>(row, [this, id = n.id] { get(id); });
            b->setKey(std::to_string(n.id));
            b->setChosen(open_ && n.id == open_->note.id);
            list_->addChild(b);
        }
        if (notes_.empty()) {
            auto none = std::make_shared<TextWidget>(fbx::xkit::tr(words_.empty() ? "No notes yet" : "No results"), textSize(TextRole::Body));
            none->setColor(ThemeRole::TextSecondary);
            none->setPadding(12);
            list_->addChild(none);
        }
    }

    // ── The open note ───────────────────────────────────────────────────────
    void showNone() {
        open_.reset();
        right_->clearChildren();
        auto hint = std::make_shared<TextWidget>(fbx::xkit::tr("Select a note or create a new one"), textSize(TextRole::Subtitle));
        hint->setColor(ThemeRole::TextSecondary);
        hint->setPadding(40);
        right_->addChild(hint);
    }

    void get(uint32_t id) {
        if (open_ && open_->note.id == id) return;
        // One that's still on its way to the disk is here, newer than there.
        for (const DocPtr& d : leaving_) if (d->note.id == id) return open(d);
        const uint32_t ask = ++asked_;
        callWithText<NotesStatusResponse>(kService, NotesOpcode::Get, NotesIdRequest{id, {}}, "",
                                          [this, ask](const NotesStatusResponse&, const std::string& text) {
            const auto records = personal::readRecords(text);
            if (ask != asked_ || records.empty()) return;        // (another was clicked since; or it's gone)
            auto d = std::make_shared<Doc>();
            d->note = personal::noteFrom(records[0]);
            open(d);
        });
    }

    void open(DocPtr d) {
        ++asked_;
        // (One on its way to the disk as well: if it can't be saved, it's tried again.)
        if (open_ && open_ != d && (open_->saving || worthSaving(*open_))) {
            leaving_.push_back(open_);
            save(open_);
        }
        std::erase(leaving_, d);
        open_ = std::move(d);
        showEditor();
        showList();
    }

    // Another program (the desktop's note card, a second window) may have changed the open
    // note: shown, unless it's being written here.
    void refreshOpen() {
        if (!open_ || open_->dirty || open_->saving || !open_->note.id) return;
        callWithText<NotesStatusResponse>(kService, NotesOpcode::Get, NotesIdRequest{open_->note.id, {}}, "",
                                          [this, d = open_](const NotesStatusResponse&, const std::string& text) {
            const auto records = personal::readRecords(text);
            if (d != open_ || d->dirty || d->saving || records.empty()) return;
            Note n = personal::noteFrom(records[0]);
            const bool same = n.title == d->note.title && n.body == d->note.body && n.color == d->note.color && n.pinned == d->note.pinned;
            d->note = std::move(n);
            if (!same) showEditor();
            else showStatus();
        });
    }

    void showEditor() {
        right_->clearChildren();

        auto bar = std::make_shared<FlexRow>();
        bar->setFixedSize(0.0f, 44);
        bar->setPadding(8);
        bar->setGap(8);
        bar->setBackgroundColor(ThemeRole::Surface);
        bar->setCrossAxisAlignment(CrossAxisAlignment::Center);
        right_->addChild(bar);

        pin_label_ = std::make_shared<TextWidget>("", textSize(TextRole::Body));
        pin_ = std::make_shared<ButtonWidget>(pin_label_, [this] { open_->note.pinned = !open_->note.pinned; changed(); showMarks(); });
        pin_->setFixedSize(84, 28);
        bar->addChild(pin_);
        colors_.clear();
        for (uint8_t i = 0; i < 5; ++i) {
            auto c = std::make_shared<ButtonWidget>(fbx::xkit::tr(kColors[i].name));
            c->setFixedSize(58, 28);
            c->onClick([this, i] { open_->note.color = i; changed(); showMarks(); });
            colors_.push_back(c);
            bar->addChild(c);
        }
        bar->addChild(std::make_shared<Spacer>(1, 1, true));
        auto del = std::make_shared<ButtonWidget>(fbx::xkit::tr("Delete"));
        del->setFixedSize(64, 28);
        del->setBackgroundColor(ThemeRole::DangerFill);
        del->onClick([this] { askToDelete(); });
        bar->addChild(del);

        auto title = std::make_shared<TextInputWidget>(open_->note.title);
        title->setPlaceholder(fbx::xkit::tr("Note title…"));
        // A new note: its title can be typed straight away.
        if (!worthSaving(*open_) && !open_->note.id) title->setAutofocus(true);
        title->setFixedSize(0.0f, 44);
        title->setPadding(12);
        title->setBackgroundColor(ThemeRole::Background);
        title->setOnChanged([this](const std::string& t) { open_->note.title = t; changed(); });
        right_->addChild(title);

        accent_ = std::make_shared<FlexRow>();
        accent_->setFixedSize(0.0f, 3);
        right_->addChild(accent_);

        auto body = std::make_shared<MultilineTextInputWidget>(open_->note.body);
        body->setPlaceholder(fbx::xkit::tr("Start writing…"));
        body->setPadding(14);
        body->setBackgroundColor(ThemeRole::Background);
        body->setOnChanged([this](const std::string& t) { open_->note.body = t; changed(); });
        auto scroll = std::make_shared<ScrollViewWidget>(body);
        scroll->setFlexGrow(1.0f);
        right_->addChild(scroll);

        auto foot = std::make_shared<FlexRow>();
        foot->setFixedSize(0.0f, 32);
        foot->setPadding(4);
        foot->setGap(12);
        foot->setBackgroundColor(ThemeRole::Surface);
        foot->setCrossAxisAlignment(CrossAxisAlignment::Center);
        count_ = std::make_shared<TextWidget>("", textSize(TextRole::Caption));
        status_ = std::make_shared<TextWidget>("", textSize(TextRole::Caption));
        foot->addChild(count_);
        foot->addChild(status_);
        foot->addChild(std::make_shared<Spacer>(1, 1, true));
        auto print_btn = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(fbx::xkit::tr("Print"), textSize(TextRole::Body)), [this] { print(); });
        print_btn->setFixedSize(60, 24);
        foot->addChild(print_btn);
        right_->addChild(foot);
        showMarks();
        showStatus();
    }

    void showMarks() {
        const Note& n = open_->note;
        pin_label_->setText(n.pinned ? ICON_PIN " " + fbx::xkit::tr("Pinned") : fbx::xkit::tr("Pin"));
        pin_->setBackgroundColor(n.pinned ? ThemeRole::Warning : ThemeRole::SurfaceRaised);
        for (size_t i = 0; i < colors_.size(); ++i) {
            const float a = n.color == i ? 1.0f : 0.45f;
            colors_[i]->setBackgroundColor(Color{kColors[i].r * a, kColors[i].g * a, kColors[i].b * a, 1.0f});
        }
        const auto& c = kColors[n.color];
        accent_->setBackgroundColor(Color{c.r, c.g, c.b, 0.85f});
    }

    void showStatus() {
        const Doc& d = *open_;
        const bool full = d.note.body.size() > personal::kMostNote;
        count_->setText(counted(d.note.body) + (full ? " - " + fbx::xkit::tr("more than a note can hold: its end won't be saved") : ""));
        count_->setColor(full ? ThemeRole::Danger : ThemeRole::TextSecondary);
        const std::string at = when(d.note.modified);
        status_->setText(d.failed ? fbx::xkit::tr("Couldn't be saved. Is the disk full? Trying again…") : d.dirty || d.saving ? (worthSaving(d) ? fbx::xkit::tr("Saving…") : "")
                         : d.note.id ? fbx::xkit::tr("Saved") + "  " + at : "");
        status_->setColor(d.failed ? ThemeRole::Danger : ThemeRole::TextSecondary);
    }

    void print() {
        if (!open_ || (open_->note.title.empty() && open_->note.body.empty())) return;
        const std::string name = open_->note.title.empty() ? fbx::xkit::tr("Note") : open_->note.title;
        Print::document(name, {}, [name, body = open_->note.body](const Print::Job& job, std::string& error) {
            return textPdf(name, body, job.paper, job.range, false, error);
        });
    }

    // ── Saving ──────────────────────────────────────────────────────────────
    // (A new note with nothing in it isn't one yet.)
    static bool worthSaving(const Doc& d) { return d.dirty && (d.note.id || !d.note.title.empty() || !d.note.body.empty()); }

    void changed() {
        open_->changed = Clock::now();
        if (!std::exchange(open_->dirty, true)) open_->since = open_->changed;
        open_->failed = false;
        showStatus();
    }

    std::vector<DocPtr> unsaved() const {
        std::vector<DocPtr> out;
        for (const DocPtr& d : leaving_) out.push_back(d);
        if (open_ && (open_->saving || worthSaving(*open_))) out.push_back(open_);
        return out;
    }

    void saveWhatsDue() {
        const auto now = Clock::now();
        for (const DocPtr& d : unsaved())
            if (!d->saving && (now - d->changed >= (d->failed ? std::chrono::milliseconds(kAgain) : kPause) || (!d->failed && now - d->since >= kLongest))) save(d);
    }

    void save(const DocPtr& d) {
        if (d->saving || !worthSaving(*d)) return;       // (one at a time: then what's changed since)
        d->saving = true;
        d->dirty = false;
        callWithText<NotesStatusResponse>(kService, d->note.id ? NotesOpcode::Update : NotesOpcode::Add, 0u, personal::writeAll<Note>({d->note}),
                                          [this, d](const NotesStatusResponse& r, const std::string&) {
            d->saving = false;
            if (d->deleted) {                            // (while it was on its way there: a new one has its number only now)
                if (r.id_) callWithText<NotesStatusResponse>(kService, NotesOpcode::Delete, NotesIdRequest{r.id_, {}}, "", nullptr);
                return closeIfSaved();
            }
            d->failed = !r.success_;
            if (r.success_) {
                d->note.id = r.id_;
                d->note.modified = static_cast<uint32_t>(std::time(nullptr));
                if (d->dirty && d != open_) save(d);
                if (!d->dirty) std::erase(leaving_, d);
            } else {
                d->dirty = true;
                d->changed = Clock::now();
                if (!r.id_ && d->note.id) {              // deleted elsewhere: what's written here isn't lost
                    d->note.id = 0;
                    d->failed = false;
                    save(d);
                } else if (r.id_) d->note.id = r.id_;    // (it's there, but not yet on the disk)
            }
            if (d == open_) showStatus();
            showList();
            closeIfSaved();
        });
    }

    void askToDelete() {
        const DocPtr d = open_;
        if (!d->note.id && !worthSaving(*d)) return showNone();
        Dialog::confirm("Delete this note?", fbx::xkit::trf("\"{0}\" will be gone for good.", {d->note.title.empty() ? fbx::xkit::tr("(untitled)") : personal::cut(d->note.title, 60)}), "Delete", [this, d] {
            d->dirty = false;
            std::erase(leaving_, d);
            if (d->saving) d->deleted = true;
            else if (d->note.id) callWithText<NotesStatusResponse>(kService, NotesOpcode::Delete, NotesIdRequest{d->note.id, {}}, "", nullptr);
            if (open_ == d) showNone();
            load();
        });
    }

    void closeIfSaved() {
        if (!closing_) return;
        const auto left = unsaved();
        if (left.empty()) return XApplication::closeWindow();
        for (const DocPtr& d : left) if (d->saving) return;
        closing_ = false;
        Dialog::show("Close without saving?", "What you wrote last couldn't be saved. The disk may be full.",
                     {{"Keep open", nullptr, true}, {"Close anyway", [] { XApplication::closeWindow(); }, false}});
    }

    std::vector<Note> notes_;                  // of each body only the line to show
    std::string words_;
    DocPtr open_;
    std::vector<DocPtr> leaving_;              // closed, but not saved yet
    uint32_t asked_ = 0;
    bool closing_ = false;

    std::shared_ptr<FlexColumn> list_, right_;
    std::shared_ptr<ButtonWidget> pin_;
    std::shared_ptr<TextWidget> pin_label_, count_, status_;
    std::shared_ptr<FlexRow> accent_;
    std::vector<std::shared_ptr<ButtonWidget>> colors_;
};

}  // namespace

int main(int argc, char** argv) {
    std::string open;                                   // --open <what>: from a notification or the search
    for (int i = 1; i + 1 < argc; ++i) if (std::strcmp(argv[i], "--open") == 0) open = argv[i + 1];
    static Notes notes;
    auto root = notes.build();
    XApplication::setOnCloseRequest([] { notes.close(); });
    XApplication::setOnEnding([] { notes.ending(); });
    return XApplication::Run(root, "/tmp/freebsdx.sock", false, false, [open](XBusClient& xbus) { notes.start(xbus, open); });
}
