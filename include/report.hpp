#pragma once

// "Relatório": everything this tool did to the PC, as one scrollable page —
// state of the PC (activation, devices), the last update session (what was
// installed, failed or skipped, and why), the final configuration and the
// test bench. Shown in its own window and saved as a text file.

#include <windows.h>

#include <string>
#include <vector>

namespace Report {

enum class Mark { Ok, Warn, Fail, Info };

struct Item {
    Mark mark = Mark::Info;
    std::wstring text;
    std::wstring detail;  // optional second line
};

struct Section {
    std::wstring title;
    std::wstring summary;  // right side of the section header, e.g. "23 instaladas · 1 falhada"
    std::vector<Item> items;
};

struct Document {
    std::wstring title;
    std::wstring subtitle;
    std::vector<Section> sections;
};

// Plain-text version (what "Guardar" writes).
std::wstring toText(const Document& document);

// Writes Relatorio_<PC>_<date>.txt on the Desktop. Returns the path or "".
std::wstring saveToDesktop(const Document& document, const std::wstring& computer);

// Modal window over `parent`.
void show(HWND parent, HINSTANCE instance, const Document& document, const std::wstring& computer);

#ifdef SU_UI_SNAPSHOT
// Developer aid: the report window rendered into a PNG.
bool renderPng(const Document& document, const std::wstring& file, int width, int height, int scroll);
#endif

}  // namespace Report
