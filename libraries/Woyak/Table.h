#pragma once

#include "ArduinoBoard.h"
#include "ArduinoWithDisplay.h"
#include "Anchor.h"
#include "Format.h"
#include "ColorX.h"
#include <vector>
#include <deque>
#include <algorithm>
#include <span>
#include <string>

///
/// <summary>
/// A utility class to display a formatted label/value(s) table on an Arduino display.
/// Supports either a simple single-value-per-row table (the legacy addRow()/setValue()
/// API, with no column headers) or a multi-column table constructed with an explicit
/// Column array, which draws a header row and a divider
/// line above the data rows. Each column - including the implicit single value column -
/// is redrawn through its own off-screen sprite, sized to fit that column's widest
/// formatted value, which avoids reprinting labels/headers and reduces flicker compared
/// to drawing each value directly to the display every frame.
/// </summary>
///
class Table
{
public:
   ///
   /// <summary>
   /// Controls horizontal alignment of a row label or column's header/values within its
   /// reserved width. Distinct from Format::Alignment since table alignment is a
   /// layout concept (tables don't support e.g. decimal alignment), not a
   /// value-formatting concept.
   /// </summary>
   ///
   enum class Alignment
   {
      LEFT,
      RIGHT,
      CENTER
   };

   ///
   /// <summary>
   /// Identifies which point of the table's bounding rectangle a position passed to
   /// setPosition() refers to. Defaults to TOP_LEFT, matching setPosition()'s original
   /// top-left-only behavior.
   /// </summary>
   ///

   ///
   /// <summary>
   /// Describes a single value column in a multi-column table: its header title, the
   /// format used to render its cell values, and an optional fixed color that overrides
   /// a cell's own value color for this column (e.g. for an ID column that should always
   /// be white regardless of row status).
   /// </summary>
   ///
   struct Column
   {
      const char* title;
      Format format;
      bool hasColor = false;
      Color color = Color::WHITE;

      ///
      /// <summary>
      /// Creates a row-label column: used only as the table's first column entry to
      /// describe the header title drawn above the row labels (e.g. "Item") and the
      /// alignment of that title/the row labels within their reserved column width. Pass
      /// "" for no title. Has no format/values of its own.
      /// </summary>
      ///
      Column(const char* title, Table::Alignment alignment = Table::Alignment::LEFT)
         : title(title), format("", _toFormatAlignment(alignment)) {}
      Column(const char* title, const char* formatStr, Table::Alignment alignment = Table::Alignment::LEFT)
         : title(title), format(formatStr, _toFormatAlignment(alignment)) {}
      Column(const char* title, const char* formatStr, Color color)
         : title(title), format(formatStr), hasColor(true), color(color) {}
      Column(const char* title, const std::string& formatStr, Table::Alignment alignment = Table::Alignment::LEFT)
         : Column(title, formatStr.c_str(), alignment) {}
      Column(const char* title, const std::string& formatStr, Color color)
         : Column(title, formatStr.c_str(), color) {}

   private:
      ///
      /// <summary>
      /// Converts a table Alignment to the Format::Alignment used internally to render
      /// the column's cell values.
      /// </summary>
      ///
      static Format::Alignment _toFormatAlignment(Table::Alignment alignment)
      {
         switch (alignment)
         {
            case Table::Alignment::RIGHT: return Format::Alignment::RIGHT;
            case Table::Alignment::CENTER: return Format::Alignment::CENTER;
            case Table::Alignment::LEFT:
            default: return Format::Alignment::LEFT;
         }
      }
   };

   ///
   /// <summary>
   /// Describes a single row's label metadata for a multi-column table: its label text and
   /// an optional fixed label color (default: Color::LABEL). Used with addRows() to define
   /// every row up front, in a single caller-owned array, instead of a manual loop over
   /// addRow() with a separately tracked row count.
   /// </summary>
   ///
   struct Row
   {
      const char* label;
      Color labelColor = Color::LABEL;

      constexpr Row(const char* label) : label(label) {}
      constexpr Row(const char* label, Color labelColor) : label(label), labelColor(labelColor) {}
   };

   ///
   /// <summary>
   /// Describes a single row's label, format string, and colors for a legacy single-value
   /// table. Used with addRows()/the matching constructor to define every row up front, in
   /// a single caller-owned array, instead of a manual loop over addRow().
   /// </summary>
   ///
   struct ValueRow
   {
      const char* label;
      const char* formatStr;
      Color labelColor = Color::LABEL;
      Color valueColor = Color::VALUE;

      constexpr ValueRow(const char* label, const char* formatStr,
         Color labelColor = Color::LABEL, Color valueColor = Color::VALUE)
         : label(label), formatStr(formatStr), labelColor(labelColor), valueColor(valueColor) {}
   };

private:
   ///
   /// <summary>
   /// Per-column cell state for a single row: the format used to render it (taken from
   /// the row's own format in legacy single-column mode, or from the table's Column
   /// array in multi-column mode), its current/drawn value text, and its current/drawn
   /// colors.
   /// </summary>
   ///
   struct Cell
   {
      Format format;
      String value;
      Color valueColor;
      Color valueBackgroundColor;
      String drawnValue;
      Color drawnValueColor;
      Color drawnValueBackgroundColor;

      Cell(const Format& fmt, Color vc)
         : format(fmt), value(""), valueColor(vc), valueBackgroundColor(Color::BLACK),
           drawnValue(""), drawnValueColor(vc), drawnValueBackgroundColor(Color::BLACK)
      {
      }
   };

   static constexpr int16_t ROW_DIVIDER_HEIGHT = 4;

   struct RowState
   {
      String label;
      String drawnLabel;
      Color labelColor;
      Color drawnLabelColor;
      Color backgroundColor = Color::BLACK;
      Color drawnBackgroundColor = Color::BLACK;
      const char* section = nullptr;
      bool hasDivider = false;
      Color dividerColor = Color::TABLE_HEADER;
      int16_t drawnY = INT16_MIN;
      std::vector<Cell> cells;

      RowState(const char* lbl, Color lc)
         : label(lbl), drawnLabel(""), labelColor(lc), drawnLabelColor(lc)
      {
      }
   };

   std::vector<RowState> _rows;
   ArduinoWithDisplay* _display;
   int16_t _x;
   int16_t _y;
   int16_t _labelWidth;
   int16_t _minLabelWidth = 0;
   int16_t _labelPixelWidth = 0;
   Alignment _labelAlignment;
   bool _labelsDrawn = false;
   bool _hasRowBackgrounds = false;
   uint8_t _textSize;
   bool _showSections = true;

   // Pixel gap inserted between adjacent columns (and between the row-label column
   // and the first value column). A negative value means "not explicitly set",
   // in which case _createSprites() defaults it to 1.5x the header text's char
   // width the first time it's needed.
   int16_t _columnSpacing = -1;

   // Optional target total table width in pixels (0 = natural content width). When
   // wider than the natural content width, the extra pixels are distributed evenly
   // across the column gaps so the table fills the target width.
   int16_t _targetWidth = 0;

   std::span<const Column> _columns;
   Color _headerColor;
   bool _headerDrawn = false;
   int8_t _sortColumn = -1;
   bool _sortAscending = true;
   Color _sortHeaderColor = Color::ORANGE;
   int16_t _lastDrawnBottomY = 0;
   std::vector<int16_t> _lastDividerYs;

    ///
    /// <summary>
    /// Converts a table Alignment to the Format::Alignment used internally to render
    /// legacy single-value row cells.
    /// </summary>
    ///
    static Format::Alignment _toFormatAlignment(Alignment alignment)
    {
       switch (alignment)
       {
          case Alignment::RIGHT: return Format::Alignment::RIGHT;
          case Alignment::CENTER: return Format::Alignment::CENTER;
          case Alignment::LEFT:
          default: return Format::Alignment::LEFT;
       }
    }

    ///
    /// <summary>
    /// Converts a Format::Alignment (as reported by a column's format) back to the
    /// table-layout Alignment used for row-label alignment.
    /// </summary>
    ///
    static Alignment _fromFormatAlignment(Format::Alignment alignment)
    {
       switch (alignment)
       {
          case Format::Alignment::RIGHT: return Alignment::RIGHT;
          case Format::Alignment::CENTER: return Alignment::CENTER;
          case Format::Alignment::LEFT:
          default: return Alignment::LEFT;
       }
    }

    ///
   /// <summary>
   /// Adds a new row to a legacy single-value table, using the given format for its one
   /// value cell. Only reachable internally (e.g. via FieldTableEditor, which owns
   /// parsed Format instances per field); sketches should use the format-string overload
   /// of addRow() instead.
   /// </summary>
   /// <param name="label">The text label for the row.</param>
   /// <param name="format">The formatter to apply to the row's value.</param>
   /// <param name="labelColor">The color to draw the label text (default: Color::LABEL).</param>
   /// <param name="valueColor">The color to draw the value text (default: Color::VALUE).</param>
   ///
   void addRow(const char* label, const Format& format, Color labelColor = Color::LABEL, Color valueColor = Color::VALUE)
   {
      RowState row(label, labelColor);
      row.cells.emplace_back(format, valueColor);
      _rows.push_back(std::move(row));

      int16_t labelLen = strlen(label);
      if (labelLen > _labelWidth)
      {
         _labelWidth = labelLen;
      }
   }

   LGFX_Sprite _labelSprite;
   std::vector<LGFX_Sprite> _sprites;
   std::vector<int16_t> _columnCharWidths;
   std::vector<int16_t> _columnX;
   std::vector<int16_t> _columnPixelWidths;
   bool _spritesCreated = false;
   int16_t _headerHeight = 0;

   ///
   /// <summary>
   /// Gets whether this table was constructed with an explicit Column array (and
   /// therefore draws a header row/divider line), as opposed to the legacy implicit
   /// single-value-column mode.
   /// </summary>
   ///
   bool _hasColumns() const
   {
      return !_columns.empty();
   }

   ///
   /// <summary>
   /// Gets the number of value columns this table draws (at least 1, even in legacy
   /// implicit single-column mode). In multi-column mode, _columns[0] is the row-label
   /// column, so the value column count is one less than _columns.size().
   /// </summary>
   ///
   size_t _valueColumnCount() const
   {
      return _hasColumns() ? _columns.size() - 1 : 1;
   }

   ///
   /// <summary>
   /// Computes the pixel Y offset (relative to _y) of a given row index, accounting for
   /// the header row (if any), section header rows, and the half-height blank row
   /// separating sections. A row starts a new section - and gets a header row (plus a
   /// separating half-row gap, unless it's the first row) drawn above it - whenever its
   /// section text is non-null. Passing _rows.size() computes the table's total pixel
   /// height.
   /// </summary>
   /// <param name="index">Zero-based row index, or _rows.size() for the total height.</param>
   /// <returns>Pixel offset from the table's Y position.</returns>
   ///
   int16_t _rowY(size_t index) const
   {
      int16_t rowHeight = _display->charH();
      int16_t halfRow = rowHeight / 2;
      int16_t y = _headerHeight;
      for (size_t i = 0; i < index; i++)
      {
         if (_showSections && _rows[i].section != nullptr)
         {
            if (i > 0)
            {
               y += halfRow;
            }
            y += rowHeight;
         }
         if (_rows[i].hasDivider)
         {
            y += ROW_DIVIDER_HEIGHT;
         }
         y += rowHeight;
      }

      if (index < _rows.size())
      {
         if (_showSections && _rows[index].section != nullptr)
         {
            if (index > 0)
            {
               y += halfRow;
            }
            y += rowHeight;
         }
         if (_rows[index].hasDivider)
         {
            y += ROW_DIVIDER_HEIGHT;
         }
      }
      return y;
   }

   ///
   /// <summary>
   /// Computes the character width of a given column: the widest formatted value across
   /// all rows' cells at that column index, widened (in multi-column mode) to also fit
   /// the column's header title.
   /// </summary>
   ///
   int16_t _columnCharWidth(size_t columnIndex) const
   {
      size_t maxLength = 0;
      for (const auto& row : _rows)
      {
         if (columnIndex < row.cells.size())
         {
            size_t len = row.cells[columnIndex].format.length();
            if (len > maxLength)
            {
               maxLength = len;
            }
         }
      }

      if (_hasColumns())
      {
         size_t titleLength = strlen(_columns[columnIndex + 1].title);
         if (titleLength > maxLength)
         {
            maxLength = titleLength;
         }
      }

      return (int16_t)maxLength;
   }

   ///
   /// <summary>
   /// Creates one sprite per value column (if not already created), each sized to fit
   /// that column's widest formatted value/title and the current font height, then loads
   /// a stable copy of the current font into each sprite so they are not affected by
   /// later display font changes. Also computes each column's pixel width/X position and
   /// the header row height.
   /// </summary>
   ///
   void _createSprites()
   {
      if (_spritesCreated)
      {
         return;
      }

      int16_t baseSpacing = (_columnSpacing >= 0)
         ? _columnSpacing
         : (int16_t)(_display->charW(_textSize) * 1.5f);

      if (_labelWidth < _minLabelWidth)
      {
         _labelWidth = _minLabelWidth;
      }

      if (_hasColumns() && _columns[0].title != nullptr)
      {
         int16_t titleLength = (int16_t)strlen(_columns[0].title);
         if (titleLength > _labelWidth)
         {
            _labelWidth = titleLength;
         }
      }

      LGFX* display = &_display->display;
      size_t columnCount = _valueColumnCount();

      _columnCharWidths.resize(columnCount);
      _columnPixelWidths.resize(columnCount);
      _columnX.resize(columnCount);

      _sprites.clear();
      _sprites.reserve(columnCount);

      int16_t spriteHeight = (int16_t)display->fontHeight();
      uint8_t size = constrain(_textSize, (uint8_t)1, (uint8_t)7);

      int16_t totalValueWidth = 0;
      for (size_t i = 0; i < columnCount; i++)
      {
         int16_t charWidth = _columnCharWidth(i);
         _columnCharWidths[i] = charWidth;

         std::string widthSample((size_t)charWidth, '0');
         int16_t pixelWidth = (int16_t)display->textWidth(widthSample.c_str());
         _columnPixelWidths[i] = pixelWidth;
         totalValueWidth += pixelWidth;

         _sprites.emplace_back(display);
         _display->createSprite(_sprites[i], pixelWidth, spriteHeight, size);
      }

      _labelPixelWidth = (int16_t)(_labelWidth * _display->charW(_textSize));
      if (_labelPixelWidth > 0)
      {
         _display->createSprite(_labelSprite, _labelPixelWidth, spriteHeight, size);
      }

      int16_t naturalWidth = _labelPixelWidth + totalValueWidth + (int16_t)columnCount * baseSpacing;
      int16_t extraWidth = (_targetWidth > naturalWidth) ? (_targetWidth - naturalWidth) : 0;
      int16_t gapAdd = extraWidth / (int16_t)columnCount;
      int16_t gapRemainder = extraWidth % (int16_t)columnCount;

      int16_t currentX = _x + _labelPixelWidth;
      for (size_t i = 0; i < columnCount; i++)
      {
         int16_t gap = baseSpacing + gapAdd + ((int16_t)i < gapRemainder ? 1 : 0);
         currentX += gap;
         _columnX[i] = currentX;
         currentX += _columnPixelWidths[i];
      }

      _headerHeight = _hasColumns() ? (_display->charH() + 2) : 0;

      _spritesCreated = true;
   }

   ///
   /// <summary>
   /// Renders a row's label text into the off-screen label sprite and pushes it atomically
   /// at the row's Y position so scrolling and label updates never flicker or leave stale
   /// trailing characters.
   /// </summary>
   /// <param name="row">Row state whose label and color should be drawn.</param>
   /// <param name="y">Top Y pixel coordinate of the row.</param>
   ///
   void _drawLabelSprite(const RowState& row, int16_t y)
   {
      if (_labelPixelWidth <= 0)
      {
         return;
      }

      _labelSprite.fillScreen((uint16_t)row.backgroundColor);

      std::string label = row.label.c_str();
      int16_t textWidth = (int16_t)_labelSprite.textWidth(label.c_str());
      int16_t textX = 0;
      switch (_labelAlignment)
      {
      case Alignment::RIGHT:
         textX = max((int16_t)0, (int16_t)(_labelPixelWidth - textWidth));
         break;

      case Alignment::CENTER:
         textX = max((int16_t)0, (int16_t)((_labelPixelWidth - textWidth) / 2));
         break;

      case Alignment::LEFT:
      default:
         textX = 0;
         break;
      }

      _labelSprite.setTextColor((uint16_t)row.labelColor, (uint16_t)row.backgroundColor);
      _labelSprite.setCursor(textX, 0);
      _labelSprite.print(label.c_str());
      _labelSprite.pushSprite(_x, y);
   }

   ///
   /// <summary>
   /// Fills the inter-column gaps of a row with its background color without touching the
   /// label or value sprite regions, preventing flicker during scrolling and row updates.
   /// </summary>
   /// <param name="y">Top Y pixel coordinate of the row.</param>
   /// <param name="rowHeight">Row height in pixels.</param>
   /// <param name="backgroundColor">Row background color.</param>
   ///
   void _fillRowGaps(int16_t y, int16_t rowHeight, Color backgroundColor)
   {
      size_t valueColumnCount = _valueColumnCount();
      int16_t gapStart = _x + _labelPixelWidth;
      if (_columnX[0] > gapStart)
      {
         _display->display.fillRect(gapStart, y, _columnX[0] - gapStart, rowHeight, (uint16_t)backgroundColor);
      }

      for (size_t c = 0; c + 1 < valueColumnCount; c++)
      {
         int16_t colGapStart = _columnX[c] + _columnPixelWidths[c];
         int16_t colGapWidth = _columnX[c + 1] - colGapStart;
         if (colGapWidth > 0)
         {
            _display->display.fillRect(colGapStart, y, colGapWidth, rowHeight, (uint16_t)backgroundColor);
         }
      }
   }

   ///
   /// <summary>
   /// Renders a cell's value into its column's sprite and pushes it over the cell's
   /// region at the given position. The sprite/column may be wider than the cell's own
   /// formatted value (e.g. widened to fit a longer header title), so any extra padding
   /// beyond the formatted value's own width is applied here according to the cell's
   /// format alignment, rather than always left-justifying the value within the sprite.
   /// </summary>
   /// <param name="cell">Cell state to draw.</param>
   /// <param name="columnIndex">Zero-based value column index.</param>
   /// <param name="y">Top Y pixel coordinate of the row.</param>
   /// <param name="rowBackgroundColor">Background color for the row (default: Color::BLACK).</param>
   ///
   void _drawValueSprite(Cell& cell, size_t columnIndex, int16_t y, Color rowBackgroundColor = Color::BLACK)
   {
      LGFX_Sprite& sprite = _sprites[columnIndex];

      // Fill the whole sprite with the row background first, so any padding added just to
      // widen this column to fit a longer header title (i.e. space beyond the formatted
      // value's own width) inherits the row background rather than being covered by a
      // per-cell value highlight.
      sprite.fillScreen((uint16_t)rowBackgroundColor);

      std::string value = cell.value.c_str();
      int16_t pixelWidth = _columnPixelWidths[columnIndex];
      int16_t valueWidth = (int16_t)sprite.textWidth(value.c_str());

      int16_t valueX;
      switch (cell.format.alignment())
      {
      case Format::Alignment::RIGHT:
         valueX = max((int16_t)0, (int16_t)(pixelWidth - valueWidth));
         break;

      case Format::Alignment::CENTER:
         valueX = max((int16_t)0, (int16_t)((pixelWidth - valueWidth) / 2));
         break;

      case Format::Alignment::LEFT:
      default:
         valueX = 0;
         break;
      }

      // Only the region behind the value's own text gets a per-cell value background
      // override, so a selection highlight hugs just the formatted value while falling
      // back to the row background when no per-cell highlight is set.
      Color cellBg = (cell.valueBackgroundColor != Color::BLACK) ? cell.valueBackgroundColor : rowBackgroundColor;
      sprite.fillRect(valueX, 0, valueWidth, sprite.height(), (uint16_t)cellBg);
      sprite.setTextColor((uint16_t)cell.valueColor, (uint16_t)cellBg);
      sprite.setCursor(valueX, 0);
      sprite.print(value.c_str());
      sprite.pushSprite(_columnX[columnIndex], y);
   }

   ///
   /// <summary>
   /// Draws a compact upward or downward triangle sort indicator at the given left X
   /// coordinate, vertically centered within the header row.
   /// </summary>
   /// <param name="leftX">Left X pixel coordinate of the triangle bounding box.</param>
   /// <param name="ascending">True for an upward triangle; false for a downward triangle.</param>
   /// <param name="color">Fill color for the triangle.</param>
   ///
   void _drawSortTriangle(int16_t leftX, bool ascending, Color color)
   {
      int16_t charH = _display->charH();
      int16_t triH = max<int16_t>(5, charH / 3);
      int16_t triW = triH | 1;
      int16_t rightX = leftX + triW - 1;
      int16_t midX = leftX + triW / 2;
      int16_t topY = _y + (charH - triH) / 2;
      int16_t botY = topY + triH - 1;

      if (ascending)
      {
         _display->display.fillTriangle(
            midX, topY,
            leftX, botY,
            rightX, botY,
            static_cast<uint16_t>(color));
      }
      else
      {
         _display->display.fillTriangle(
            leftX, topY,
            rightX, topY,
            midX, botY,
            static_cast<uint16_t>(color));
      }
   }

   ///
   /// <summary>
   /// Draws the column header row (right-aligned titles matching each column's width),
   /// optional sort indicator triangle, and a thin divider line beneath it, once per
   /// invalidate()/construction or sort change.
   /// </summary>
   ///
   void _drawHeader()
   {
      if (!_hasColumns() || _headerDrawn)
      {
         return;
      }

      size_t valueColumnCount = _valueColumnCount();
      int16_t lineWidth = (_columnX[valueColumnCount - 1] + _columnPixelWidths[valueColumnCount - 1]) - _x;
      _display->display.fillRect(_x, _y, lineWidth, _headerHeight, static_cast<uint16_t>(Color::BLACK));

      int16_t charH = _display->charH();
      int16_t triH = max<int16_t>(5, charH / 3);
      int16_t triW = triH | 1;

      if (_columns[0].title != nullptr)
      {
         Color labelHeaderColor = (_sortColumn == 0) ? _sortHeaderColor : _headerColor;
         std::string title = _columns[0].title;
         int16_t padding = _labelWidth - (int16_t)title.length();

         _display->setCursor(_x, _y);

         if (_labelAlignment == Alignment::RIGHT)
         {
            for (int16_t p = 0; p < padding; p++)
            {
               _display->print(" ", labelHeaderColor);
            }
         }

         _display->print(title, labelHeaderColor);

         if (_labelAlignment == Alignment::LEFT)
         {
            for (int16_t p = 0; p < padding; p++)
            {
               _display->print(" ", labelHeaderColor);
            }
         }

         if (_sortColumn == 0)
         {
            int16_t titleWidth = (int16_t)_display->display.textWidth(title.c_str());
            int16_t labelPixelWidth = (int16_t)(_labelWidth * _display->charW(_textSize));
            int16_t triLeftX = (_labelAlignment == Alignment::LEFT)
               ? (_x + titleWidth + 4)
               : max<int16_t>(_x, _x + labelPixelWidth - titleWidth - 4 - triW);
            _drawSortTriangle(triLeftX, _sortAscending, _sortHeaderColor);
         }
      }

      for (size_t i = 0; i < valueColumnCount; i++)
      {
         bool isSortedCol = (_sortColumn == static_cast<int8_t>(i + 1));
         Color color = isSortedCol
            ? _sortHeaderColor
            : (_columns[i + 1].hasColor ? _columns[i + 1].color : _headerColor);
         const char* rawTitle = (_columns[i + 1].title != nullptr) ? _columns[i + 1].title : "";
         std::string title = rawTitle;
         int16_t charWidth = _columnCharWidths[i];
         if ((int16_t)title.length() < charWidth)
         {
            title = std::string((size_t)(charWidth - title.length()), ' ') + title;
         }

         _display->setCursor(_columnX[i], _y);
         _display->print(title, color);

         if (isSortedCol)
         {
            int16_t titleWidth = (int16_t)_display->display.textWidth(rawTitle);
            int16_t colRightX = _columnX[i] + _columnPixelWidths[i];
            int16_t triLeftX = (titleWidth > 0)
               ? max<int16_t>(_x, colRightX - titleWidth - 4 - triW)
               : max<int16_t>(_x, colRightX - triW - 1);
            _drawSortTriangle(triLeftX, _sortAscending, _sortHeaderColor);
         }
      }

      int16_t lineY = _y + _display->charH();
      _display->drawLine(_x, lineY, _x + lineWidth - 1, lineY, _headerColor);

      _headerDrawn = true;
   }

   ///
   /// <summary>
   /// Sets the value of an existing cell, formatting it via the cell's own format.
   /// Shared by every typed setValue() overload.
   /// </summary>
   ///
   template<typename T>
   void _setCellValue(size_t rowIndex, size_t columnIndex, const T& value, Color valueColor)
   {
      if (rowIndex >= _rows.size())
      {
         return;
      }

      RowState& row = _rows[rowIndex];
      if (columnIndex >= row.cells.size())
      {
         return;
      }

      Cell& cell = row.cells[columnIndex];
      cell.value = cell.format.toString(value).c_str();
      cell.valueColor = valueColor;
   }

   ///
   /// <summary>
   /// Sets the value of an existing cell, formatting it via the cell's own format, while
   /// preserving the cell's current value color. Shared by every color-preserving
   /// setValue() overload.
   /// </summary>
   ///
   template<typename T>
   void _setCellValue(size_t rowIndex, size_t columnIndex, const T& value)
   {
      if (rowIndex >= _rows.size())
      {
         return;
      }

      RowState& row = _rows[rowIndex];
      if (columnIndex >= row.cells.size())
      {
         return;
      }

      Cell& cell = row.cells[columnIndex];
      cell.value = cell.format.toString(value).c_str();
   }

public:
   ///
   /// <summary>
   /// Initializes a new instance of the Table class as a legacy single-value
   /// table: each row supplies its own format via addRow(), values are set via
   /// setValue(rowIndex, value, color), and no header row/divider line is drawn.
   /// </summary>
   /// <param name="display">The display interface to draw onto.</param>
   /// <param name="x">The X coordinate for the top-left corner of the table.</param>
   /// <param name="y">The Y coordinate for the top-left corner of the table.</param>
   /// <param name="textSize">The text size applied automatically before drawing labels and values.</param>
   /// <param name="labelAlignment">Alignment of the row label text within its reserved column width (default: RIGHT).</param>
   ///
   Table(ArduinoWithDisplay* display, int16_t x, int16_t y, uint8_t textSize = DEFAULT_TEXT_SIZE,
      Alignment labelAlignment = Alignment::RIGHT)
      : _display(display), _x(x), _y(y), _labelWidth(0), _labelAlignment(labelAlignment), _textSize(textSize),
        _columns(), _headerColor(Color::TABLE_HEADER),
        _labelSprite(display != nullptr ? &display->display : nullptr)
   {
   }

   ///
   /// <summary>
   /// Initializes a new instance of the Table class as a legacy single-value table,
   /// adding the given rows immediately (equivalent to calling addRows(rows) right after
   /// construction). Values are set via setValue(rowIndex, value, color), and no header
   /// row/divider line is drawn.
   /// </summary>
   /// <param name="display">The display interface to draw onto.</param>
   /// <param name="x">The X coordinate for the top-left corner of the table.</param>
   /// <param name="y">The Y coordinate for the top-left corner of the table.</param>
   /// <param name="rows">Row label/format metadata, one entry per row to add.</param>
   /// <param name="textSize">The text size applied automatically before drawing labels and values.</param>
   /// <param name="labelAlignment">Alignment of the row label text within its reserved column width (default: RIGHT).</param>
   ///
   Table(ArduinoWithDisplay* display, int16_t x, int16_t y, std::span<const ValueRow> rows,
      uint8_t textSize = DEFAULT_TEXT_SIZE, Alignment labelAlignment = Alignment::RIGHT)
      : _display(display), _x(x), _y(y), _labelWidth(0), _labelAlignment(labelAlignment), _textSize(textSize),
        _columns(), _headerColor(Color::TABLE_HEADER),
        _labelSprite(display != nullptr ? &display->display : nullptr)
   {
      addRows(rows);
   }

   ///
   /// <summary>
   /// Initializes a new instance of the Table class as a multi-column table: each
   /// row's cells are automatically created (one per column) via addRow(label), values
   /// are set per column via setValue(rowIndex, columnIndex, value, color), and a header
   /// row plus a divider line are drawn above the data rows.
   /// </summary>
   /// <param name="display">The display interface to draw onto.</param>
   /// <param name="x">The X coordinate for the top-left corner of the table.</param>
   /// <param name="y">The Y coordinate for the top-left corner of the table.</param>
   /// <param name="columns">Column metadata (title + format), owned by the caller and expected to outlive this object. columns[0] is the row-label column; its alignment governs the row labels/header title.</param>
   /// <param name="textSize">The text size applied automatically before drawing labels, headers, and values.</param>
   /// <param name="headerColor">The color used to draw the column header row (unless a column overrides it).</param>
   ///
   Table(ArduinoWithDisplay* display, int16_t x, int16_t y, std::span<const Column> columns,
      uint8_t textSize = DEFAULT_TEXT_SIZE, Color headerColor = Color::TABLE_HEADER)
      : _display(display), _x(x), _y(y), _labelWidth(0),
        _labelAlignment(columns.empty() ? Alignment::LEFT : _fromFormatAlignment(columns[0].format.alignment())),
        _textSize(textSize), _columns(columns), _headerColor(headerColor),
        _labelSprite(display != nullptr ? &display->display : nullptr)
   {
   }

   ///
   /// <summary>
   /// Initializes a new instance of the Table class as a multi-column table, adding
   /// the given rows immediately (equivalent to calling addRows(rows) right after
   /// construction). Values are set per column via setValue(rowIndex, columnIndex, value,
   /// color), and a header row plus a divider line are drawn above the data rows.
   /// </summary>
   /// <param name="display">The display interface to draw onto.</param>
   /// <param name="x">The X coordinate for the top-left corner of the table.</param>
   /// <param name="y">The Y coordinate for the top-left corner of the table.</param>
   /// <param name="columns">Column metadata (title + format), owned by the caller and expected to outlive this object. columns[0] is the row-label column; its alignment governs the row labels/header title.</param>
   /// <param name="rows">Row label metadata, one entry per row to add.</param>
   /// <param name="textSize">The text size applied automatically before drawing labels, headers, and values.</param>
   /// <param name="headerColor">The color used to draw the column header row (unless a column overrides it).</param>
   ///
   Table(ArduinoWithDisplay* display, int16_t x, int16_t y, std::span<const Column> columns,
      std::span<const Row> rows, uint8_t textSize = DEFAULT_TEXT_SIZE, Color headerColor = Color::TABLE_HEADER)
      : _display(display), _x(x), _y(y), _labelWidth(0),
        _labelAlignment(columns.empty() ? Alignment::LEFT : _fromFormatAlignment(columns[0].format.alignment())),
        _textSize(textSize), _columns(columns), _headerColor(headerColor),
        _labelSprite(display != nullptr ? &display->display : nullptr)
   {
      addRows(rows);
   }

   ///
   /// <summary>
   /// Sets the pixel gap inserted between adjacent columns (and between the row-label
   /// column and the first value column), overriding the default of 1.5x the header
   /// text's char width. Must be called before the table is first drawn/positioned,
   /// since column layout is computed once and cached.
   /// </summary>
   /// <param name="columnSpacing">The gap, in pixels, to insert between columns.</param>
   ///
   void setColumnSpacing(int16_t columnSpacing)
   {
      _columnSpacing = columnSpacing;
   }

   ///
   /// <summary>
   /// Sets a target total pixel width for the table. When larger than the table's natural
   /// content width, the extra space is distributed evenly across the column gaps so the
   /// columns and divider lines span the full width. Pass 0 to revert to natural width.
   /// </summary>
   /// <param name="width">Target total width in pixels, or 0 for natural content width.</param>
   ///
   void setWidth(int16_t width)
   {
      _targetWidth = max((int16_t)0, width);
      invalidate();
   }

   ///
   /// <summary>
   /// Sets a minimum character width for the row-label column so column positions stay
   /// fixed even as visible row labels change (e.g. during scrolling or dynamic updates).
   /// Pass 0 to size the label column strictly from the current rows.
   /// </summary>
   /// <param name="charWidth">Minimum label column width in characters.</param>
   ///
   void setLabelWidth(int16_t charWidth)
   {
      _minLabelWidth = max((int16_t)0, charWidth);
      if (_labelWidth < _minLabelWidth)
      {
         _labelWidth = _minLabelWidth;
      }
      invalidate();
   }

   ///
   /// <summary>
   /// Highlights the specified column header and draws an ascending or descending sort
   /// indicator triangle beside its title. Pass -1 to clear the sort indicator.
   /// </summary>
   /// <param name="columnIndex">Zero-based table column index (0 = label column, 1..N = value columns), or -1 for none.</param>
   /// <param name="ascending">True for ascending (upward triangle); false for descending (downward triangle).</param>
   /// <param name="sortColor">Color for the sorted header text and triangle (default: Color::ORANGE).</param>
   ///
   void setSortIndicator(int8_t columnIndex, bool ascending = true, Color sortColor = Color::ORANGE)
   {
      if (_sortColumn == columnIndex && _sortAscending == ascending && _sortHeaderColor == sortColor)
      {
         return;
      }

      _sortColumn = columnIndex;
      _sortAscending = ascending;
      _sortHeaderColor = sortColor;
      _headerDrawn = false;
   }

   ///
   /// <summary>
   /// Clears any active column sort indicator from the header row.
   /// </summary>
   ///
   void clearSortIndicator()
   {
      setSortIndicator(-1);
   }

   ///
   /// <summary>
   /// Tests whether a screen point falls on one of the table's column headers and returns
   /// the zero-based column index (0 = label column, 1..N = value columns), or -1 if the
   /// point is outside the header band. Horizontal boundaries split each inter-column gap
   /// at its midpoint for forgiving touch hit-testing.
   /// </summary>
   /// <param name="point">Screen coordinates to test.</param>
   /// <param name="extraVerticalPad">Extra touch padding in pixels above and below the header band (default: 6).</param>
   /// <returns>Zero-based column index if hit, or -1 if not on a column header.</returns>
   ///
   int8_t hitTestHeaderColumn(Point16 point, int16_t extraVerticalPad = 6) const
   {
      if (!_hasColumns() || !_spritesCreated || _rows.empty() || _columnX.empty())
      {
         return -1;
      }

      int16_t topY = _y - extraVerticalPad;
      int16_t bottomY = _y + _headerHeight + extraVerticalPad;
      if (point.y < topY || point.y > bottomY)
      {
         return -1;
      }

      size_t valueColumnCount = _valueColumnCount();
      int16_t tableRightX = _columnX[valueColumnCount - 1] + _columnPixelWidths[valueColumnCount - 1];
      if (point.x < _x || point.x >= tableRightX)
      {
         return -1;
      }

      int16_t labelRightX = _x + (int16_t)(_labelWidth * _display->charW(_textSize));
      int16_t firstSplitX = (labelRightX + _columnX[0]) / 2;
      if (point.x < firstSplitX)
      {
         return 0;
      }

      for (size_t i = 0; i < valueColumnCount; i++)
      {
         int16_t nextSplitX = (i + 1 < valueColumnCount)
            ? ((_columnX[i] + _columnPixelWidths[i] + _columnX[i + 1]) / 2)
            : tableRightX;
         if (point.x < nextSplitX)
         {
            return static_cast<int8_t>(i + 1);
         }
      }

      return -1;
   }

   ///
   /// <summary>
   /// Overrides the Format used for a single cell (for example, to include units on a
   /// summary/total row while omitting them on item rows). Rebuilds column sprites on the
   /// next draw() if the column width changed.
   /// </summary>
   /// <param name="rowIndex">Zero-based index of the row to update.</param>
   /// <param name="columnIndex">Zero-based index of the value column to update.</param>
   /// <param name="format">Format to apply to the cell.</param>
   ///
   void setCellFormat(size_t rowIndex, size_t columnIndex, const Format& format)
   {
      if (rowIndex >= _rows.size())
      {
         return;
      }

      RowState& row = _rows[rowIndex];
      if (columnIndex >= row.cells.size())
      {
         return;
      }

      row.cells[columnIndex].format = format;
      invalidate();
   }

   ///
   /// <summary>
   /// Removes all rows from the table and forces the next draw() call to rebuild the
   /// column sprites and redraw everything from scratch, e.g. so addRow() can be called
   /// again to build a completely different set of rows (see FieldTableEditor::setFields()).
   /// </summary>
   ///
   void clearRows()
   {
      _rows.clear();
      _labelWidth = _minLabelWidth;
      invalidate();
   }

   ///
   /// <summary>
   /// Truncates the table to at most count rows without tearing down sprites or redrawing
   /// the header; the next draw() erases any newly vacated rows at the bottom.
   /// </summary>
   /// <param name="count">Maximum number of rows to retain.</param>
   ///
   void truncateRows(size_t count)
   {
      if (count < _rows.size())
      {
         _rows.erase(_rows.begin() + count, _rows.end());
      }
   }

   ///
   /// <summary>
   /// Updates an existing row's label text and color in place so scrolling and re-sorting
   /// can repaint rows via the off-screen label sprite without rebuilding the table.
   /// </summary>
   /// <param name="rowIndex">Zero-based index of the row to update.</param>
   /// <param name="label">New label text.</param>
   /// <param name="labelColor">Color to draw the label text (default: Color::LABEL).</param>
   ///
   void setLabel(size_t rowIndex, const char* label, Color labelColor = Color::LABEL)
   {
      if (rowIndex >= _rows.size())
      {
         return;
      }

      _rows[rowIndex].label = label;
      _rows[rowIndex].labelColor = labelColor;

      int16_t labelLen = (int16_t)strlen(label);
      if (labelLen > _labelWidth)
      {
         _labelWidth = labelLen;
         invalidate();
      }
   }

   ///
   /// <summary>
   /// Gets the number of rows currently in the table.
   /// </summary>
   /// <returns>The current row count.</returns>
   ///
   size_t rowCount() const
   {
      return _rows.size();
   }

     ///
    /// <summary>
    /// Adds a new row to a legacy single-value table, parsing the given format string into
    /// a Format owned internally by the table (so callers don't need to declare a named
    /// Format variable for every row), using a non-default label color. Not valid for
    /// tables constructed with an explicit Column array; use addRow(label, labelColor)
    /// instead for those.
    /// </summary>
     /// <param name="label">The text label for the row.</param>
     /// <param name="labelColor">The color to draw the label text.</param>
     /// <param name="formatStr">Pattern containing optional prefix/postfix and # placeholders.</param>
     /// <param name="valueColor">The color to draw the value text (default: Color::VALUE).</param>
     ///
     void addRow(const char* label, Color labelColor, const char* formatStr,
        Color valueColor = Color::VALUE)
     {
        addRow(label, Format(formatStr), labelColor, valueColor);
     }

    ///
    /// <summary>
    /// Adds a new row to a legacy single-value table, parsing the given format string into
    /// a Format owned internally by the table, using an explicit label color. Overload of
    /// addRow(label, labelColor, const char* formatStr, ...) accepting a std::string so
    /// callers don't need to call .c_str() themselves.
    /// </summary>
    /// <param name="label">The text label for the row.</param>
    /// <param name="labelColor">The color to draw the label text.</param>
    /// <param name="formatStr">Pattern containing optional prefix/postfix and # placeholders.</param>
    /// <param name="valueColor">The color to draw the value text (default: Color::VALUE).</param>
    ///
    void addRow(const char* label, Color labelColor, const std::string& formatStr,
       Color valueColor = Color::VALUE)
    {
       addRow(label, labelColor, formatStr.c_str(), valueColor);
    }

     ///
    /// <summary>
    /// Adds a new row to a legacy single-value table, parsing the given format string into
    /// a Format owned internally by the table (so callers don't need to declare a named
    /// Format variable for every row), using the default label color. Not valid for tables
    /// constructed with an explicit Column array; use addRow(label, labelColor) instead for
    /// those.
    /// </summary>
     /// <param name="label">The text label for the row.</param>
     /// <param name="formatStr">Pattern containing optional prefix/postfix and # placeholders.</param>
     /// <param name="valueColor">The color to draw the value text (default: Color::VALUE).</param>
     ///
     void addRow(const char* label, const char* formatStr, Color valueColor = Color::VALUE)
     {
        addRow(label, Color::LABEL, formatStr, valueColor);
     }

     ///
    /// <summary>
    /// Adds a new row to a legacy single-value table, parsing the given format string into
    /// a Format owned internally by the table, using the default label color. Overload of
    /// addRow(label, const char* formatStr, ...) accepting a std::string so callers don't
    /// need to call .c_str() themselves.
    /// </summary>
     /// <param name="label">The text label for the row.</param>
     /// <param name="formatStr">Pattern containing optional prefix/postfix and # placeholders.</param>
     /// <param name="valueColor">The color to draw the value text (default: Color::VALUE).</param>
     ///
     void addRow(const char* label, const std::string& formatStr, Color valueColor = Color::VALUE)
     {
        addRow(label, Color::LABEL, formatStr.c_str(), valueColor);
     }

   ///
   /// <summary>
   /// Adds a new row to a multi-column table, creating one cell per configured column,
   /// each using that column's format and (if set) its fixed color, otherwise
   /// Color::VALUE. Only valid for tables constructed with an explicit Column array.
   /// </summary>
   /// <param name="label">The text label for the row.</param>
   /// <param name="labelColor">The color to draw the label text (default: Color::LABEL).</param>
   ///
   void addRow(const char* label, Color labelColor = Color::LABEL)
   {
      if (!_hasColumns())
      {
         return;
      }

      RowState row(label, labelColor);
      for (size_t i = 1; i < _columns.size(); i++)
      {
         Color valueColor = _columns[i].hasColor ? _columns[i].color : Color::VALUE;
         row.cells.emplace_back(_columns[i].format, valueColor);
      }
      _rows.push_back(std::move(row));

      int16_t labelLen = strlen(label);
      if (labelLen > _labelWidth)
      {
         _labelWidth = labelLen;
      }
   }

   ///
   /// <summary>
   /// Adds every row described by rows, in order, to a multi-column table. Equivalent to
   /// calling addRow(row.label, row.labelColor) once per entry, but lets callers define
   /// their table's rows as a single static array (see Column/addRow(s) above) instead of
   /// looping over a separately tracked row count.
   /// </summary>
   /// <param name="rows">Row label metadata, one entry per row to add.</param>
   ///
   void addRows(std::span<const Row> rows)
   {
      for (const auto& row : rows)
      {
         addRow(row.label, row.labelColor);
      }
   }

   ///
   /// <summary>
   /// Adds every row described by rows, in order, to a legacy single-value table.
   /// Equivalent to calling addRow(row.label, row.labelColor, row.formatStr, row.valueColor)
   /// once per entry, but lets callers define their table's rows as a
   /// single static array instead of looping over a separately tracked row count.
   /// </summary>
   /// <param name="rows">Row label/format metadata, one entry per row to add.</param>
   ///
   void addRows(std::span<const ValueRow> rows)
   {
         for (const auto& row : rows)
         {
            addRow(row.label, row.labelColor, row.formatStr, row.valueColor);
         }
      }

   ///
   /// <summary>
   /// Sets whether section header rows (see setSection()) are drawn and reserved space for.
   /// Defaults to true.
   /// </summary>
   /// <param name="showSections">True to draw section headers, false to suppress them.</param>
   ///
   void setShowSections(bool showSections)
   {
      _showSections = showSections;
      _labelsDrawn = false;
   }

   ///
   /// <summary>
   /// Sets the section header text drawn above a row, e.g. "Plot" or "Measured". A row with
   /// no section set (the default) is drawn as part of the previous row's section. Set
   /// showSections(false) to suppress drawing/reserving space for section headers entirely.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="section">Section header text, or nullptr for no header.</param>
   ///
   void setSection(size_t rowIndex, const char* section)
   {
      if (rowIndex < _rows.size())
      {
         _rows[rowIndex].section = section;
         _labelsDrawn = false;
      }
   }

   ///
   /// <summary>
   /// Clears all row divider lines without invalidating sprites or redrawing the header.
   /// </summary>
   ///
   void clearRowDividers()
   {
      for (auto& row : _rows)
      {
         row.hasDivider = false;
      }
   }

   ///
   /// <summary>
   /// Draws a horizontal divider line immediately above the specified row using the
   /// table's header color.
   /// </summary>
   /// <param name="rowIndex">Zero-based index of the row to precede with a divider line.</param>
   ///
   void setRowDivider(size_t rowIndex)
   {
      setRowDivider(rowIndex, _headerColor);
   }

   ///
   /// <summary>
   /// Draws a horizontal divider line immediately above the specified row.
   /// </summary>
   /// <param name="rowIndex">Zero-based index of the row to precede with a divider line.</param>
   /// <param name="color">Color of the divider line.</param>
   ///
   void setRowDivider(size_t rowIndex, Color color)
   {
      if (rowIndex < _rows.size())
      {
         _rows[rowIndex].hasDivider = true;
         _rows[rowIndex].dividerColor = color;
      }
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new double value to display.</param>
   /// <param name="valueColor">The color to draw the updated value (default: Color::VALUE).</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, double value, Color valueColor)
   {
      _setCellValue(rowIndex, columnIndex, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new double value to display.</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, double value)
   {
      _setCellValue(rowIndex, columnIndex, value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new double value to display.</param>
   /// <param name="valueColor">The color to draw the updated value.</param>
   ///
   void setValue(size_t rowIndex, double value, Color valueColor)
   {
      setValue(rowIndex, (size_t)0, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new double value to display.</param>
   ///
   void setValue(size_t rowIndex, double value)
   {
      setValue(rowIndex, (size_t)0, value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new float value to display.</param>
   /// <param name="valueColor">The color to draw the updated value (default: Color::VALUE).</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, float value, Color valueColor)
   {
      _setCellValue(rowIndex, columnIndex, (double)value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new float value to display.</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, float value)
   {
      _setCellValue(rowIndex, columnIndex, (double)value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new float value to display.</param>
   /// <param name="valueColor">The color to draw the updated value.</param>
   ///
   void setValue(size_t rowIndex, float value, Color valueColor)
   {
      setValue(rowIndex, (size_t)0, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new float value to display.</param>
   ///
   void setValue(size_t rowIndex, float value)
   {
      setValue(rowIndex, (size_t)0, value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new int value to display.</param>
   /// <param name="valueColor">The color to draw the updated value (default: Color::VALUE).</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, int value, Color valueColor)
   {
      _setCellValue(rowIndex, columnIndex, (double)value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new int value to display.</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, int value)
   {
      _setCellValue(rowIndex, columnIndex, (double)value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new int value to display.</param>
   /// <param name="valueColor">The color to draw the updated value.</param>
   ///
   void setValue(size_t rowIndex, int value, Color valueColor)
   {
      setValue(rowIndex, (size_t)0, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new int value to display.</param>
   ///
   void setValue(size_t rowIndex, int value)
   {
      setValue(rowIndex, (size_t)0, value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new unsigned long value to display.</param>
   /// <param name="valueColor">The color to draw the updated value (default: Color::VALUE).</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, unsigned long value, Color valueColor)
   {
      _setCellValue(rowIndex, columnIndex, (double)value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new unsigned long value to display.</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, unsigned long value)
   {
      _setCellValue(rowIndex, columnIndex, (double)value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new unsigned long value to display.</param>
   /// <param name="valueColor">The color to draw the updated value.</param>
   ///
   void setValue(size_t rowIndex, unsigned long value, Color valueColor)
   {
      setValue(rowIndex, (size_t)0, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new unsigned long value to display.</param>
   ///
   void setValue(size_t rowIndex, unsigned long value)
   {
      setValue(rowIndex, (size_t)0, value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new size_t value to display.</param>
   /// <param name="valueColor">The color to draw the updated value (default: Color::VALUE).</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, size_t value, Color valueColor)
   {
      _setCellValue(rowIndex, columnIndex, (double)value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new size_t value to display.</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, size_t value)
   {
      _setCellValue(rowIndex, columnIndex, (double)value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new String value to display.</param>
   /// <param name="valueColor">The color to draw the updated value (default: Color::VALUE).</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, const String& value, Color valueColor)
   {
      _setCellValue(rowIndex, columnIndex, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new String value to display.</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, const String& value)
   {
      _setCellValue(rowIndex, columnIndex, value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new String value to display.</param>
   /// <param name="valueColor">The color to draw the updated value.</param>
   ///
   void setValue(size_t rowIndex, const String& value, Color valueColor)
   {
      setValue(rowIndex, (size_t)0, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new String value to display.</param>
   ///
   void setValue(size_t rowIndex, const String& value)
   {
      setValue(rowIndex, (size_t)0, value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new std::string value to display.</param>
   /// <param name="valueColor">The color to draw the updated value (default: Color::VALUE).</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, const std::string& value, Color valueColor)
   {
      _setCellValue(rowIndex, columnIndex, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new std::string value to display.</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, const std::string& value)
   {
      _setCellValue(rowIndex, columnIndex, value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new std::string value to display.</param>
   /// <param name="valueColor">The color to draw the updated value.</param>
   ///
   void setValue(size_t rowIndex, const std::string& value, Color valueColor)
   {
      setValue(rowIndex, (size_t)0, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new std::string value to display.</param>
   ///
   void setValue(size_t rowIndex, const std::string& value)
   {
      setValue(rowIndex, (size_t)0, value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new character array value to display.</param>
   /// <param name="valueColor">The color to draw the updated value (default: Color::VALUE).</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, const char* value, Color valueColor)
   {
      _setCellValue(rowIndex, columnIndex, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in the given column, for multi-column
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="value">The new character array value to display.</param>
   ///
   void setValue(size_t rowIndex, size_t columnIndex, const char* value)
   {
      _setCellValue(rowIndex, columnIndex, value);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value tables.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new character array value to display.</param>
   /// <param name="valueColor">The color to draw the updated value.</param>
   ///
   void setValue(size_t rowIndex, const char* value, Color valueColor)
   {
      setValue(rowIndex, (size_t)0, value, valueColor);
   }

   ///
   /// <summary>
   /// Sets the value of an existing row's cell in column 0, for legacy single-value
   /// tables, preserving the cell's current value color.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="value">The new character array value to display.</param>
   ///
   void setValue(size_t rowIndex, const char* value)
   {
      setValue(rowIndex, (size_t)0, value);
   }

   ///
   /// <summary>
   /// Sets a row's cell to a placeholder string (via the cell format's toNoValueString())
   /// to indicate no value is currently available, as opposed to a legitimate NaN reading.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="valueColor">The color to draw the placeholder value (default: Color::VALUE).</param>
   /// <param name="noValueChar">Character used to fill each digit position.</param>
   ///
   void setValueNone(size_t rowIndex, size_t columnIndex, Color valueColor = Color::VALUE, char noValueChar = '-')
   {
      if (rowIndex >= _rows.size())
      {
         return;
      }

      RowState& row = _rows[rowIndex];
      if (columnIndex >= row.cells.size())
      {
         return;
      }

      Cell& cell = row.cells[columnIndex];
      cell.value = cell.format.toNoValueString(noValueChar).c_str();
      cell.valueColor = valueColor;
   }

   ///
   /// <summary>
   /// Sets a row's cell in column 0 to a placeholder string (via the cell format's
   /// toNoValueString()) to indicate no value is currently available, as opposed to a
   /// legitimate NaN reading.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="valueColor">The color to draw the placeholder value (default: Color::VALUE).</param>
   /// <param name="noValueChar">Character used to fill each digit position.</param>
   ///
   void setValueNone(size_t rowIndex, Color valueColor = Color::VALUE, char noValueChar = '-')
   {
      setValueNone(rowIndex, (size_t)0, valueColor, noValueChar);
   }

   ///
   /// <summary>
   /// Sets the background color drawn behind a row's cell, e.g. to highlight a currently
   /// selected/editable row. Defaults to Color::DARKGRAY for every cell.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="columnIndex">The zero-based index of the column to update.</param>
   /// <param name="valueBackgroundColor">The background color to draw behind the value.</param>
   ///
   void setValueBackgroundColor(size_t rowIndex, size_t columnIndex, Color valueBackgroundColor)
   {
      if (rowIndex >= _rows.size())
      {
         return;
      }

      RowState& row = _rows[rowIndex];
      if (columnIndex >= row.cells.size())
      {
         return;
      }

      row.cells[columnIndex].valueBackgroundColor = valueBackgroundColor;
   }

   ///
   /// <summary>
   /// Sets the background color drawn behind a row's cell in column 0, e.g. to highlight a
   /// currently selected/editable row. Defaults to Color::DARKGRAY for every cell.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="valueBackgroundColor">The background color to draw behind the value.</param>
   ///
   void setValueBackgroundColor(size_t rowIndex, Color valueBackgroundColor)
   {
      setValueBackgroundColor(rowIndex, (size_t)0, valueBackgroundColor);
   }

   ///
   /// <summary>
   /// Sets the color drawn for a row's label text.
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="labelColor">The color to draw the label text.</param>
   ///
   void setLabelColor(size_t rowIndex, Color labelColor)
   {
      if (rowIndex < _rows.size())
      {
         _rows[rowIndex].labelColor = labelColor;
      }
   }

   ///
   /// <summary>
   /// Sets the background color drawn across an entire row (label, inter-column gaps, and
   /// all value cells without an explicit per-cell background override).
   /// </summary>
   /// <param name="rowIndex">The zero-based index of the row to update.</param>
   /// <param name="backgroundColor">The background color for the row (default: Color::BLACK).</param>
   ///
   void setRowBackgroundColor(size_t rowIndex, Color backgroundColor = Color::BLACK)
   {
      if (rowIndex < _rows.size())
      {
         _rows[rowIndex].backgroundColor = backgroundColor;
         if (backgroundColor != Color::BLACK)
         {
            _hasRowBackgrounds = true;
         }
      }
   }

   ///
   /// <summary>
   /// Draws the table onto the configured display. On the first call (or after
   /// invalidate()), draws the header row/divider line (if configured) plus labels and
   /// values for every row; on subsequent calls, only redraws the value of a cell when
   /// its text or color has changed, since labels/headers never change and formatted
   /// values share a fixed width, avoiding unnecessary display writes.
   /// </summary>
   ///
   void draw()
   {
      if (_display == nullptr)
      {
         return;
      }

      if (_display->getTextSize() != _textSize)
      {
         _display->setTextSize(_textSize);
      }

      if (!_spritesCreated)
      {
         _createSprites();
      }

      if (!_headerDrawn)
      {
         _drawHeader();
      }

      size_t valueColumnCount = _valueColumnCount();
      int16_t lineWidth = (_columnX[valueColumnCount - 1] + _columnPixelWidths[valueColumnCount - 1]) - _x;
      int16_t rowHeight = _display->charH();

      std::vector<int16_t> newDividerYs;
      for (size_t i = 0; i < _rows.size(); i++)
      {
         if (_rows[i].hasDivider)
         {
            newDividerYs.push_back(_y + _rowY(i) - 3);
         }
      }

      for (int16_t oldLineY : _lastDividerYs)
      {
         if (std::find(newDividerYs.begin(), newDividerYs.end(), oldLineY) == newDividerYs.end())
         {
            _display->drawLine(_x, oldLineY, _x + lineWidth - 1, oldLineY, Color::BLACK);
         }
      }

      for (size_t i = 0; i < _rows.size(); i++)
      {
         RowState& row = _rows[i];
         int16_t y = _y + _rowY(i);
         bool rowMoved = (row.drawnY != y);

         if (_showSections && row.section != nullptr && (!_labelsDrawn || rowMoved))
         {
            int16_t dividerOffset = row.hasDivider ? ROW_DIVIDER_HEIGHT : 0;
            _display->setCursor(_x, y - rowHeight - dividerOffset);
            _display->println(row.section, Color::SECTION_HEADER, Color::BLACK);
         }

         if (row.hasDivider)
         {
            int16_t lineY = y - 3;
            bool dividerChanged = !_labelsDrawn ||
               (std::find(_lastDividerYs.begin(), _lastDividerYs.end(), lineY) == _lastDividerYs.end());
            if (dividerChanged)
            {
               _display->display.fillRect(_x, y - ROW_DIVIDER_HEIGHT, lineWidth, ROW_DIVIDER_HEIGHT, (uint16_t)Color::BLACK);
               _display->drawLine(_x, lineY, _x + lineWidth - 1, lineY, row.dividerColor);
            }
         }

         bool rowBgChanged = (row.backgroundColor != row.drawnBackgroundColor);
         if (_hasRowBackgrounds && (!_labelsDrawn || rowMoved || rowBgChanged))
         {
            _fillRowGaps(y, rowHeight, row.backgroundColor);
         }

         bool labelNeedsDraw = !_labelsDrawn || rowMoved || rowBgChanged ||
            (row.label != row.drawnLabel) || (row.labelColor != row.drawnLabelColor);
         if (labelNeedsDraw)
         {
            _drawLabelSprite(row, y);
            row.drawnLabel = row.label;
            row.drawnLabelColor = row.labelColor;
         }

         for (size_t c = 0; c < row.cells.size(); c++)
         {
            Cell& cell = row.cells[c];
            if (!_labelsDrawn || rowMoved || rowBgChanged ||
               (cell.value != cell.drawnValue) ||
               (cell.valueColor != cell.drawnValueColor) ||
               (cell.valueBackgroundColor != cell.drawnValueBackgroundColor))
            {
               _drawValueSprite(cell, c, y, row.backgroundColor);

               cell.drawnValue = cell.value;
               cell.drawnValueColor = cell.valueColor;
               cell.drawnValueBackgroundColor = cell.valueBackgroundColor;
            }
         }

         row.drawnBackgroundColor = row.backgroundColor;
         row.drawnY = y;
      }

      int16_t newBottomY = _y + _rowY(_rows.size());
      if (_lastDrawnBottomY > newBottomY)
      {
         _display->display.fillRect(_x, newBottomY, lineWidth, _lastDrawnBottomY - newBottomY, (uint16_t)Color::BLACK);
      }
      _lastDrawnBottomY = newBottomY;
      _lastDividerYs = std::move(newDividerYs);
      _labelsDrawn = true;
   }

   ///
   /// <summary>
   /// Moves the table so that the given anchor point of its bounding rectangle is placed
   /// at (x, y), and forces the next draw() call to redraw every label and value from
   /// scratch at the new location. The table's width/height (see getWidth()) is used to
   /// compute the top-left position for anchors other than TOP_LEFT, so this reflects the
   /// table's current rows/columns at the time of the call.
   /// </summary>
   /// <param name="x">The X coordinate of the anchor point; negative values offset from the right edge.</param>
   /// <param name="y">The Y coordinate of the anchor point; negative values offset from the bottom edge.</param>
   /// <param name="anchor">Which point of the table's bounding rectangle (x, y) refers to (default: TOP_LEFT).</param>
   ///
   void setPosition(int16_t x, int16_t y, Anchor anchor = Anchor::TOP_LEFT)
   {
      _display->normalizeCoords(x, y);

      if (anchor != Anchor::TOP_LEFT)
      {
         int16_t width = getWidth();
         int16_t height = _rowY(_rows.size());

         if (anchor == Anchor::TOP_RIGHT || anchor == Anchor::BOTTOM_RIGHT || anchor == Anchor::MIDDLE_RIGHT)
         {
            x -= width;
         }
         else if (anchor == Anchor::CENTER || anchor == Anchor::TOP_CENTER || anchor == Anchor::BOTTOM_CENTER)
         {
            x -= width / 2;
         }

         if (anchor == Anchor::BOTTOM_LEFT || anchor == Anchor::BOTTOM_RIGHT || anchor == Anchor::BOTTOM_CENTER)
         {
            y -= height;
         }
         else if (anchor == Anchor::CENTER || anchor == Anchor::MIDDLE_LEFT || anchor == Anchor::MIDDLE_RIGHT)
         {
            y -= height / 2;
         }
      }

      _x = x;
      _y = y;
      invalidate();
   }

   ///
   /// <summary>
   /// Moves the table so that the given anchor point of its bounding rectangle is placed
   /// at pos, and forces the next draw() call to redraw every label and value from
   /// scratch at the new location.
   /// </summary>
   /// <param name="pos">The coordinate of the anchor point.</param>
   /// <param name="anchor">Which point of the table's bounding rectangle pos refers to (default: TOP_LEFT).</param>
   ///
   void setPosition(Point16 pos, Anchor anchor = Anchor::TOP_LEFT)
   {
      setPosition(pos.x, pos.y, anchor);
   }

   ///
   /// <summary>
   /// Computes the table's bounding rectangle, based on its top-left position, its
   /// content width (see getWidth()), and the total height of all its rows (plus the
   /// header row, if any). Useful for laying out other content (e.g. a value field)
   /// relative to the table's actual bounds.
   /// </summary>
   /// <returns>The table's bounding rectangle, in pixels.</returns>
   ///
   Rect16 getRect()
   {
      int16_t width = getWidth();
      int16_t height = _rowY(_rows.size());
      return Rect16{ (uint16_t)_x, (uint16_t)_y, (uint16_t)width, (uint16_t)height };
   }

   ///
   /// <summary>
   /// Forces the next draw() call to redraw everything from scratch and rebuild the
   /// per-column sprites (e.g. after the display area was cleared, the table's position
   /// changed, or the font/size changed).
   /// </summary>
   ///
   void invalidate()
   {
      _labelsDrawn = false;
      _headerDrawn = false;
      _lastDividerYs.clear();
      _lastDrawnBottomY = 0;
      if (_spritesCreated)
      {
         _labelSprite.unloadFont();
         _labelSprite.deleteSprite();
         for (auto& sprite : _sprites)
         {
            sprite.unloadFont();
            sprite.deleteSprite();
         }
         _sprites.clear();
         _spritesCreated = false;
      }
   }

   ///
   /// <summary>
   /// Computes the total pixel width the table needs to display its label and value
   /// column(s), based on the longest label and the widest formatted value/title across
   /// all columns. Useful for laying out other content (e.g. a plot) relative to the
   /// table's actual content width rather than a guessed fixed width.
   /// </summary>
   /// <returns>The required width, in pixels.</returns>
   ///
   int16_t getWidth()
   {
      if (!_spritesCreated)
      {
         _display->setTextSize(_textSize);
         _createSprites();
      }

      size_t columnCount = _valueColumnCount();
      int16_t lastColumnRight = _columnX[columnCount - 1] + _columnPixelWidths[columnCount - 1];
      return lastColumnRight - _x;
   }
};
