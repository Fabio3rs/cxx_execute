// Uses xlnt through the generated module only: writes an XLSX with cells,
// a formula, styles, a date, a range and a merge, rereads it and reads it
// again in streaming mode. Run by make_module_integration (real_xlnt).
#include <print>
import xlnt;
#include <string>

int main() {
    const std::string path = "consumer.xlsx";
    {
        xlnt::workbook wb;
        auto ws = wb.active_sheet();
        ws.title("Data");
        ws.cell("A1").value(42);
        ws.cell("B1").value("hello");
        ws.cell("C1").value(3.5);
        ws.cell("D1").value(xlnt::date(2024, 2, 29));
        ws.cell("A2").formula("=A1*2");
        auto font = xlnt::font().bold(true).size(14).color(xlnt::color::red());
        ws.cell("B1").font(font);
        ws.cell("C1").number_format(xlnt::number_format::percentage());
        ws.cell("A3").fill(xlnt::fill::solid(xlnt::rgb_color(0, 255, 0)));
        ws.cell("A4").alignment(xlnt::alignment().horizontal(xlnt::horizontal_alignment::center));
        for (auto row : ws.range("A5:C6"))
            for (auto c : row) c.value(c.reference().to_string());
        ws.merge_cells("A8:B8");
        wb.save(path);
    }
    xlnt::workbook wb;
    wb.load(path);
    auto ws = wb.sheet_by_title("Data");
    if (ws.cell("A1").value<int>() != 42) return 1;
    if (ws.cell("B1").value<std::string>() != "hello") return 2;
    if (!ws.cell("B1").font().bold()) return 3;
    if (ws.cell("A2").formula() != "A1*2") return 4;
    if (ws.cell("D1").data_type() != xlnt::cell_type::number || !ws.cell("D1").is_date()) return 5;
    auto d = ws.cell("D1").value<xlnt::date>();
    if (d.year != 2024 || d.month != 2 || d.day != 29) return 6;
    if (ws.cell("C6").value<std::string>() != "C6") return 7;
    if (ws.merged_ranges().size() != 1) return 8;
    if (ws.cell("A3").fill().pattern_fill().foreground().get().rgb().green() != 255) return 9;
    // streaming read of the workbook written above
    xlnt::streaming_workbook_reader r;
    r.open(path);
    auto titles = r.sheet_titles();
    if (titles.empty() || titles.front() != "Data") return 10;
    r.begin_worksheet("Data");
    long sum = 0, cells = 0;
    while (r.has_cell()) {
        auto c = r.read_cell();
        ++cells;
        if (c.reference().to_string() == "A1") sum += c.value<int>();
    }
    r.end_worksheet();
    if (sum != 42 || cells < 8) { std::println("sum={} cells={}", sum, cells); return 11; }
    std::println("xlnt module consumer OK (cells={}, date={}-{}-{})", cells, d.year, d.month, d.day);
}
