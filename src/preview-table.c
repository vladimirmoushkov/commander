#include "preview-table.h"

#include <archive.h>
#include <archive_entry.h>
#include <string.h>

/* Bound decoded XML, table shape, shared strings and displayed text
 * independently. Never extract files, evaluate formulas or follow links. */
#define MAX_XML (8 * 1024 * 1024)
#define MAX_ROWS 200
#define MAX_COLUMNS 32
#define MAX_CELL 64
#define MAX_STRINGS 32768

typedef struct
{
  char *cells[MAX_ROWS][MAX_COLUMNS];
  guint widths[MAX_COLUMNS];
  guint rows, columns, column;
  gboolean truncated;
} Table;

static guint
cell_width (const char *text)
{
  guint width = 0;
  for (; *text; text = g_utf8_next_char (text))
    {
      gunichar c = g_utf8_get_char (text);
      if (!g_unichar_iszerowidth (c))
        width += g_unichar_iswide (c) ? 2 : 1;
    }
  return width;
}

static void
add_cell (Table *table, const char *text)
{
  if (table->rows == MAX_ROWS || table->column == MAX_COLUMNS)
    {
      table->truncated = TRUE;
      return;
    }
  g_autoptr(GString) cell = g_string_new (NULL);
  for (guint i = 0; *text; text = g_utf8_next_char (text), i++)
    {
      if (i == MAX_CELL)
        {
          table->truncated = TRUE;
          g_string_append (cell, "…");
          break;
        }
      gunichar c = g_utf8_get_char (text);
      g_string_append_unichar (cell, g_unichar_iscntrl (c) ? ' ' : c);
    }
  guint col = table->column++;
  guint width = cell_width (cell->str);
  table->widths[col] = MAX (table->widths[col], width);
  table->cells[table->rows][col] = g_string_free (g_steal_pointer (&cell), FALSE);
  table->columns = MAX (table->columns, table->column);
}

static void
end_row (Table *table)
{
  if (table->rows < MAX_ROWS)
    table->rows++;
  else
    table->truncated = TRUE;
  table->column = 0;
}

static char *
render_table (Table *table, gboolean office)
{
  g_autoptr(GString) out = g_string_new (office ? "First worksheet" : "Table");
  g_string_append_printf (out, "   ·   %u rows   ·   %u columns", table->rows, table->columns);
  if (table->truncated)
    g_string_append (out, "   ·   Preview limit reached");
  g_string_append (out, "\n\n");
  for (int row = -1; row < (int) table->rows; row++)
    {
      if (row < 0)
        g_string_append (out, "    ");
      else
        g_string_append_printf (out, "%3d ", row + 1);
      for (guint col = 0; col < table->columns; col++)
        {
          char heading[] = { col < 26 ? ' ' : 'A', 'A' + col % 26, 0 };
          const char *text = row < 0 ? heading : table->cells[row][col];
          if (!text)
            text = "";
          guint width = MAX (table->widths[col], 2);
          g_string_append_printf (out, "│ %s%*s ", text, (int) (width - cell_width (text)), "");
        }
      g_string_append_c (out, '\n');
    }
  return g_string_free (g_steal_pointer (&out), FALSE);
}

static gboolean
parse_delimited (Table *table, GBytes *bytes, char separator, GCancellable *cancel)
{
  gsize length;
  const char *text = g_bytes_get_data (bytes, &length);
  if (!length || !g_utf8_validate (text, length, NULL))
    return FALSE;
  g_autoptr(GString) field = g_string_new (NULL);
  gboolean quoted = FALSE;
  gsize start = length >= 3 && memcmp (text, "\xef\xbb\xbf", 3) == 0 ? 3 : 0;
  for (gsize i = start; i < length; i++)
    {
      if (table->rows == MAX_ROWS)
        {
          table->truncated = TRUE;
          break;
        }
      if (!(i % 8192) && g_cancellable_is_cancelled (cancel))
        return FALSE;
      char c = text[i];
      if (c == '"' && (quoted || field->len == 0))
        {
          if (quoted && i + 1 < length && text[i + 1] == '"')
            {
              g_string_append_c (field, '"');
              i++;
            }
          else
            quoted = !quoted;
        }
      else if (!quoted && (c == separator || c == '\n' || c == '\r'))
        {
          add_cell (table, field->str);
          g_string_truncate (field, 0);
          if (c != separator)
            {
              end_row (table);
              if (c == '\r' && i + 1 < length && text[i + 1] == '\n')
                i++;
            }
        }
      else
        g_string_append_c (field, c);
    }
  if (field->len || table->column || text[length - 1] == '"')
    {
      add_cell (table, field->str);
      end_row (table);
    }
  return !quoted;
}

typedef struct
{
  Table *table;
  GPtrArray *strings;
  GString *value;
  gboolean shared, ods, finished, in_row, in_cell, collecting, string_index;
  guint repeat, rows;
  char *fallback;
} Sheet;

static const char *
attribute (const char **keys, const char **values, const char *key)
{
  for (guint i = 0; keys[i]; i++)
    if (g_str_equal (keys[i], key))
      return values[i];
  return NULL;
}

static guint
repeat_count (const char *value, guint limit)
{
  return value ? CLAMP (g_ascii_strtoull (value, NULL, 10), 1, limit + 1) : 1;
}

static void
start_element (GMarkupParseContext *context G_GNUC_UNUSED, const char *tag,
               const char **keys, const char **values, gpointer data,
               GError **error G_GNUC_UNUSED)
{
  Sheet *sheet = data;
  Table *table = sheet->table;
  if (sheet->finished)
    return;
  if (sheet->shared)
    {
      if (g_str_equal (tag, "si"))
        g_string_truncate (sheet->value, 0);
      if (g_str_equal (tag, "t"))
        sheet->collecting = TRUE;
      return;
    }
  if (g_str_equal (tag, sheet->ods ? "table:table-row" : "row"))
    {
      /* XLSX omits blank rows. Keep worksheet coordinates aligned with
       * the source and never pull out-of-range data into the sample. */
      const char *number = sheet->ods ? NULL : attribute (keys, values, "r");
      guint64 row;
      if (number && g_ascii_string_to_unsigned (number, 10, 1, G_MAXUINT64, &row, NULL))
        {
          if (row > MAX_ROWS)
            {
              table->truncated = TRUE;
              sheet->finished = TRUE;
              return;
            }
          table->rows = MAX (table->rows, (guint) row - 1);
        }
      sheet->in_row = TRUE;
      sheet->rows = repeat_count (attribute (keys, values, "table:number-rows-repeated"), MAX_ROWS);
    }
  if (!sheet->in_row)
    return;
  if (g_str_equal (tag, sheet->ods ? "table:table-cell" : "c") ||
      (sheet->ods && g_str_equal (tag, "table:covered-table-cell")))
    {
      sheet->in_cell = TRUE;
      sheet->repeat = repeat_count (attribute (keys, values, "table:number-columns-repeated"), MAX_COLUMNS);
      sheet->string_index = !sheet->ods && g_strcmp0 (attribute (keys, values, "t"), "s") == 0;
      g_string_truncate (sheet->value, 0);
      g_free (sheet->fallback);
      sheet->fallback = g_strdup (attribute (keys, values, "office:value"));
      const char *reference = attribute (keys, values, "r");
      guint column = 0;
      while (reference && g_ascii_isalpha (*reference) && column <= MAX_COLUMNS)
        column = column * 26 + g_ascii_toupper (*reference++) - 'A' + 1;
      if (column > table->column)
        table->column = MIN (column - 1, MAX_COLUMNS);
    }
  else if (sheet->in_cell && (sheet->ods ? g_str_equal (tag, "text:p") :
           (g_str_equal (tag, "t") || g_str_equal (tag, "v"))))
    sheet->collecting = TRUE;
}

static void
end_element (GMarkupParseContext *context G_GNUC_UNUSED, const char *tag,
             gpointer data, GError **error G_GNUC_UNUSED)
{
  Sheet *sheet = data;
  Table *table = sheet->table;
  if (sheet->finished)
    return;
  if (g_str_equal (tag, "t") || g_str_equal (tag, "v") || g_str_equal (tag, "text:p"))
    sheet->collecting = FALSE;
  if (sheet->shared)
    {
      if (g_str_equal (tag, "si") && sheet->strings->len < MAX_STRINGS)
        g_ptr_array_add (sheet->strings, g_strdup (sheet->value->str));
      return;
    }
  if (sheet->in_cell && (g_str_equal (tag, "c") || g_str_equal (tag, "table:table-cell") ||
                         g_str_equal (tag, "table:covered-table-cell")))
    {
      const char *text = sheet->value->str;
      if (sheet->string_index)
        {
          guint64 index;
          text = g_ascii_string_to_unsigned (text, 10, 0, MAX_STRINGS, &index, NULL) &&
                 index < sheet->strings->len ? g_ptr_array_index (sheet->strings, index) : "…";
        }
      else if (!*text && sheet->fallback)
        text = sheet->fallback;
      for (guint i = 0; i < sheet->repeat; i++)
        add_cell (table, text);
      sheet->in_cell = FALSE;
    }
  if (sheet->in_row && g_str_equal (tag, sheet->ods ? "table:table-row" : "row"))
    {
      guint original = table->rows;
      end_row (table);
      for (guint i = 1; i < sheet->rows && table->rows < MAX_ROWS; i++)
        {
          for (guint c = 0; c < table->columns; c++)
            add_cell (table, table->cells[original][c] ? table->cells[original][c] : "");
          end_row (table);
        }
      if (original + sheet->rows > MAX_ROWS)
        table->truncated = TRUE;
      sheet->in_row = FALSE;
    }
  if (sheet->ods && g_str_equal (tag, "table:table"))
    sheet->finished = TRUE;
}

static void
element_text (GMarkupParseContext *context G_GNUC_UNUSED, const char *text, gsize length,
              gpointer data, GError **error G_GNUC_UNUSED)
{
  Sheet *sheet = data;
  if (sheet->collecting)
    g_string_append_len (sheet->value, text, length);
}

static gboolean
parse_sheet (Table *table, GByteArray *xml, GPtrArray *strings,
             gboolean shared, gboolean ods, GCancellable *cancel)
{
  GMarkupParser parser = { start_element, end_element, element_text, NULL, NULL };
  g_autoptr(GString) value = g_string_new (NULL);
  Sheet sheet = { .table = table, .value = value, .strings = strings, .shared = shared, .ods = ods };
  g_autoptr(GMarkupParseContext) context = g_markup_parse_context_new (
    &parser, G_MARKUP_TREAT_CDATA_AS_TEXT, &sheet, NULL);
  gboolean ok = TRUE;
  for (gsize i = 0; ok && i < xml->len; i += 65536)
    ok = !g_cancellable_is_cancelled (cancel) &&
         g_markup_parse_context_parse (context, (char *) xml->data + i,
                                       MIN (65536, xml->len - i), NULL);
  g_free (sheet.fallback);
  return ok && g_markup_parse_context_end_parse (context, NULL);
}

static gboolean
parse_office (Table *table, GBytes *bytes, gboolean ods, GCancellable *cancel)
{
  struct archive *zip = archive_read_new ();
  archive_read_support_format_zip (zip);
  gsize size;
  const void *input = g_bytes_get_data (bytes, &size);
  g_autoptr(GByteArray) sheet = g_byte_array_new ();
  g_autoptr(GByteArray) shared = g_byte_array_new ();
  gboolean ok = archive_read_open_memory (zip, input, size) == ARCHIVE_OK;
  struct archive_entry *entry;
  for (guint i = 0; ok && i < 2048 && archive_read_next_header (zip, &entry) == ARCHIVE_OK; i++)
    {
      const char *name = archive_entry_pathname (entry);
      GByteArray *xml = g_strcmp0 (name, ods ? "content.xml" : "xl/worksheets/sheet1.xml") == 0
                      ? sheet : !ods && g_strcmp0 (name, "xl/sharedStrings.xml") == 0 ? shared : NULL;
      if (!xml)
        continue;
      if (xml->len || archive_entry_size (entry) > MAX_XML)
        {
          ok = FALSE;
          break;
        }
      for (;;)
        {
          char buffer[32768];
          la_ssize_t n = archive_read_data (zip, buffer, sizeof buffer);
          if (n <= 0 || xml->len + n > MAX_XML || g_cancellable_is_cancelled (cancel))
            {
              ok = n == 0;
              break;
            }
          g_byte_array_append (xml, (const guint8 *) buffer, n);
        }
    }
  archive_read_free (zip);
  g_autoptr(GPtrArray) strings = g_ptr_array_new_with_free_func (g_free);
  return ok && sheet->len &&
         (!shared->len || parse_sheet (table, shared, strings, TRUE, FALSE, cancel)) &&
         parse_sheet (table, sheet, strings, FALSE, ods, cancel);
}

char *
preview_table (PreviewFormat format, GBytes *bytes, GCancellable *cancel, GError **error)
{
  g_autofree Table *table = g_new0 (Table, 1);
  gboolean office = format == PREVIEW_ODS || format == PREVIEW_XLSX;
  gboolean ok = office ? parse_office (table, bytes, format == PREVIEW_ODS, cancel)
                       : parse_delimited (table, bytes, format == PREVIEW_TSV ? '\t' : ',', cancel);
  char *result = ok ? render_table (table, office) : NULL;
  for (guint r = 0; r < MAX_ROWS; r++)
    for (guint c = 0; c < MAX_COLUMNS; c++)
      g_free (table->cells[r][c]);
  if (!ok && office)
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                         "Cannot preview this workbook. The worksheet may be missing, invalid or larger than 8 MiB.");
  return result;
}
