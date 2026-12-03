"use strict";

const $ = (id) => document.getElementById(id);
const editor = $("sql");
const highlight = $("highlight");
const lineNumbers = $("line-numbers");
const resultContent = $("result-content");
const integerFormat = new Intl.NumberFormat();
const numberFormat = new Intl.NumberFormat(undefined, { maximumFractionDigits: 6 });
const dateFormat = new Intl.DateTimeFormat(undefined, { dateStyle: "medium", timeStyle: "short" });

const examples = {
  regions: {
    title: "Sales by region",
    sql: "SELECT\n  region,\n  COUNT(*) AS orders,\n  SUM(units) AS total_units,\n  SUM(revenue) AS revenue\nFROM sales\nGROUP BY region\nORDER BY revenue DESC;",
  },
  products: {
    title: "Top products",
    sql: "SELECT product, SUM(units) AS units, SUM(revenue) AS revenue\nFROM sales\nGROUP BY product\nORDER BY revenue DESC\nLIMIT 10;",
  },
  daily: {
    title: "Daily revenue",
    sql: "SELECT sale_date, SUM(revenue) AS revenue\nFROM sales\nGROUP BY sale_date\nORDER BY sale_date;",
  },
};

const keywords = new Set(
  "select with from where as union intersect except group by having qualify order limit offset approximate using index indexes refresh ivf probes asc desc nulls first last over partition rows range groups unbounded preceding following current row row_number rank dense_rank first_value last_value filter and or not in between like is cast distinct all join inner left right full cross outer on null true false count sum avg min max coalesce abs upper lower length case when then else end create table if exists insert into values update set delete drop show tables describe explain begin transaction commit rollback int64 integer double bool boolean text string vector array_value array_distance array_cosine_distance array_cosine_similarity array_inner_product array_negative_inner_product vector_dims vector_normalize".split(" ")
);
const sqlTokens = /--[^\n]*|\/\*[\s\S]*?(?:\*\/|$)|'(?:''|[^'])*(?:'|$)|"(?:""|[^"])*(?:"|$)|\b[A-Za-z_][A-Za-z0-9_]*\b|\b\d+(?:\.\d+)?(?:e[+\-]?\d+)?\b/gi;

const state = {
  tabs: [],
  active: null,
  nextId: 1,
  nextExecution: 1,
  ready: false,
  workspace: "",
  history: [],
  tables: [],
  schemas: new Map(),
  openTables: new Set(),
  tableErrors: new Map(),
  catalogRevision: 0,
  catalogError: "",
  pageSize: 25,
};

function element(tag, className = "", text) {
  const item = document.createElement(tag);
  if (className) item.className = className;
  if (text !== undefined) item.textContent = text;
  return item;
}

async function request(path, options) {
  const response = await fetch(path, options);
  const payload = await response.json();
  if (!response.ok) throw new Error(payload.error || `Request returned ${response.status}.`);
  return payload;
}

function postJson(path, data) {
  return request(path, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(data),
  });
}

function activeTab() {
  return state.tabs.find((tab) => tab.id === state.active);
}

function store() {
  if (!state.workspace) return;
  try {
    localStorage.setItem(`stratum:${state.workspace}`, JSON.stringify({
      active: state.active,
      tabs: state.tabs.map(({ id, title, sql }) => ({ id, title, sql })),
      history: state.history,
    }));
  } catch {
    // The editor stays usable when local browser storage is unavailable or full.
  }
}

function restore() {
  try {
    const saved = JSON.parse(localStorage.getItem(`stratum:${state.workspace}`) || "null");
    if (!Array.isArray(saved?.tabs)) return false;
    for (const draft of saved.tabs.slice(0, 12)) {
      if (typeof draft.title !== "string" || typeof draft.sql !== "string") continue;
      const tab = makeTab(draft.title.slice(0, 80), draft.sql.slice(0, 1024 * 1024));
      state.tabs.push(tab);
      if (draft.id === saved.active) state.active = tab.id;
    }
    state.history = Array.isArray(saved.history) ? saved.history.filter((entry) =>
      typeof entry?.sql === "string" && typeof entry.date === "string" && typeof entry.title === "string"
    ).slice(0, 24) : [];
    state.active ??= state.tabs[0]?.id;
    return state.tabs.length > 0;
  } catch {
    return false;
  }
}

function makeTab(title, sql) {
  const id = state.nextId++;
  return { id, title: title || `Query ${id}`, sql, result: null, plan: null, error: "",
    pending: "", execution: null, resultSource: null, view: "table", page: 0, metric: null };
}

function addTab(title = "", sql = "") {
  if (state.tabs.length >= 12) {
    notify("Close a query tab before opening another.");
    return null;
  }
  const tab = makeTab(title, sql);
  state.tabs.push(tab);
  selectTab(tab);
  return tab;
}

function selectTab(tab) {
  state.active = tab.id;
  $("query-title").textContent = tab.title;
  editor.value = tab.sql;
  editor.setSelectionRange(0, 0);
  editor.scrollTop = 0;
  editor.scrollLeft = 0;
  paintEditor();
  paintTabs();
  paintResults();
  store();
}

function closeTab(tab) {
  const index = state.tabs.indexOf(tab);
  state.tabs.splice(index, 1);
  if (state.active !== tab.id) {
    paintTabs();
    store();
    return;
  }
  if (state.tabs.length === 0) state.tabs.push(makeTab("", ""));
  selectTab(state.tabs[Math.min(index, state.tabs.length - 1)]);
}

function paintTabs() {
  const tabs = $("editor-tabs");
  tabs.replaceChildren();
  for (const tab of state.tabs) {
    const current = tab.id === state.active;
    const wrapper = element("div", `editor-tab${current ? " is-active" : ""}`);
    const main = element("button");
    main.type = "button";
    main.title = tab.title;
    main.setAttribute("aria-pressed", String(current));
    const icon = element("span", "query-icon");
    icon.setAttribute("aria-hidden", "true");
    main.append(icon, element("span", "tab-label", tab.title));
    main.addEventListener("click", () => selectTab(tab));
    const close = element("button", "close-tab", "×");
    close.type = "button";
    close.setAttribute("aria-label", `Close ${tab.title}`);
    close.addEventListener("click", () => closeTab(tab));
    wrapper.append(main, close);
    tabs.append(wrapper);
    if (current) tabs.scrollLeft = Math.max(0, wrapper.offsetLeft - tabs.offsetLeft - tabs.clientWidth + wrapper.offsetWidth + 4);
  }
  paintControls();
}

function syncScroll() {
  highlight.scrollTop = editor.scrollTop;
  highlight.scrollLeft = editor.scrollLeft;
  lineNumbers.style.transform = `translateY(${-editor.scrollTop}px)`;
}

function paintCursor() {
  const before = editor.value.slice(0, editor.selectionStart);
  let row = 1;
  for (const char of before) if (char === "\n") row++;
  $("cursor-position").textContent = `Ln ${row}, Col ${before.length - before.lastIndexOf("\n")}`;
}

function paintEditor() {
  const sql = editor.value;
  const lines = sql.split("\n").length;
  lineNumbers.textContent = Array.from({ length: lines }, (_, index) => index + 1).join("\n");
  if (sql.length > 20_000) {
    highlight.textContent = sql + "\n";
  } else {
    const fragment = document.createDocumentFragment();
    let position = 0;
    for (const token of sql.matchAll(sqlTokens)) {
      const [text] = token;
      const style = text.startsWith("--") || text.startsWith("/*") ? "sql-comment" :
        text.startsWith("'") ? "sql-string" :
        text.startsWith('"') ? "sql-identifier" :
        /^\d/.test(text) ? "sql-number" :
        keywords.has(text.toLowerCase()) ? "sql-keyword" : "";
      fragment.append(sql.slice(position, token.index));
      fragment.append(style ? element("span", style, text) : text);
      position = token.index + text.length;
    }
    fragment.append(sql.slice(position), "\n");
    highlight.replaceChildren(fragment);
  }
  syncScroll();
  paintCursor();
  paintControls();
}

function paintControls() {
  const tab = activeTab();
  const busy = Boolean(tab?.pending);
  const disabled = !state.ready || busy || !editor.value.trim();
  $("run-query").disabled = disabled;
  $("explain-query").disabled = disabled;
  $("run-label").textContent = tab?.pending === "query" ? "Running…" : "Run query";
  $("explain-query").textContent = tab?.pending === "plan" ? "Planning…" : "Explain";
  $("input-prompt").textContent = tab?.pending === "query" ? "[*]:" : `[${tab?.execution ?? " "}]:`;
}

function paintResultAge(tab) {
  $("previous-run").hidden = !tab?.result || tab.view === "plan" || tab.resultSource === tab.sql;
}

let saveTimer;
function editorInput() {
  const tab = activeTab();
  if (!tab) return;
  tab.sql = editor.value;
  paintEditor();
  paintResultAge(tab);
  clearTimeout(saveTimer);
  saveTimer = setTimeout(store, 200);
}

const quote = (identifier) => `"${identifier.replaceAll('"', '""')}"`;
const tableSql = (table) => `SELECT *\nFROM ${quote(table)}\nLIMIT 100;`;

async function requestCatalog(reset = false) {
  const ticket = ++state.catalogRevision;
  try {
    const catalog = await request("/api/catalog");
    if (ticket !== state.catalogRevision) return;
    state.tables = catalog.rows.map(([name]) => name);
    state.catalogError = "";
    if (reset) {
      state.schemas.clear();
      state.tableErrors.clear();
    }
    for (const name of state.openTables) {
      if (!state.tables.includes(name)) state.openTables.delete(name);
    }
    paintCatalog();
    for (const name of state.openTables) {
      if (!state.schemas.has(name)) void requestSchema(name);
    }
  } catch (error) {
    if (ticket !== state.catalogRevision) return;
    state.catalogError = error.message;
    paintCatalog();
  }
}

async function requestSchema(name) {
  const revision = state.catalogRevision;
  try {
    const result = await postJson("/api/query", { sql: `DESCRIBE ${quote(name)}` });
    if (revision !== state.catalogRevision) return;
    state.schemas.set(name, result.rows);
    state.tableErrors.delete(name);
  } catch (error) {
    if (revision !== state.catalogRevision) return;
    state.tableErrors.set(name, error.message);
  }
  if (state.openTables.has(name)) paintCatalog();
}

function toggleTable(name) {
  if (state.openTables.has(name)) state.openTables.delete(name);
  else {
    state.openTables.add(name);
    if (!state.schemas.has(name)) {
      state.tableErrors.delete(name);
      void requestSchema(name);
    }
  }
  paintCatalog();
}

function paintCatalog() {
  const list = $("tables");
  const focused = document.activeElement?.classList.contains("table-button")
    ? document.activeElement.dataset.table : null;
  const filter = $("filter-tables").value.trim().toLowerCase();
  const visible = filter ? state.tables.filter((name) => name.toLowerCase().includes(filter)) : state.tables;
  list.replaceChildren();
  $("table-count").textContent = state.catalogError ? "" : String(state.tables.length);
  if (state.catalogError || !visible.length) {
    list.append(element("p", "side-note", state.catalogError ||
      (state.tables.length ? "No matching tables." : "No tables yet.")));
    return;
  }
  for (const name of visible) {
    const isOpen = state.openTables.has(name);
    const item = element("div", "table-item");
    const button = element("button", "table-button");
    button.type = "button";
    button.dataset.table = name;
    button.setAttribute("aria-expanded", String(isOpen));
    button.setAttribute("aria-controls", `schema-${name}`);
    const icon = element("span", "table-icon");
    icon.setAttribute("aria-hidden", "true");
    const arrow = element("span", "chevron", "›");
    arrow.setAttribute("aria-hidden", "true");
    button.append(icon, element("span", "", name), arrow);
    button.addEventListener("click", () => toggleTable(name));
    const details = element("div", "table-schema");
    details.id = `schema-${name}`;
    details.hidden = !isOpen;
    item.append(button, details);
    list.append(item);
    if (name === focused) button.focus({ preventScroll: true });
    if (!isOpen) continue;
    const schema = state.schemas.get(name);
    if (!schema) {
      details.append(element("p", "side-note", state.tableErrors.get(name) || "Loading columns…"));
      continue;
    }
    for (const [column, type, nullable] of schema) {
      if (details.children.length >= 30) {
        details.append(element("p", "side-note", `${schema.length - 30} more columns. Use DESCRIBE to see them.`));
        break;
      }
      const cell = element("div", "schema-cell");
      const code = element("code", "", column);
      code.title = column;
      const key = element("small", "", type);
      key.title = nullable ? "Allows NULL" : "Required";
      cell.append(code, key);
      details.append(cell);
    }
    const preview = element("button", "preview-table", "Preview table ↗");
    preview.type = "button";
    preview.addEventListener("click", () => openTable(name));
    details.append(preview);
  }
}

function openTable(name) {
  openAndRun(name, tableSql(name));
  setSidebar(false);
}

function openAndRun(title, sql) {
  let tab = activeTab();
  if (tab && !tab.sql.trim() && !tab.pending && !tab.result) {
    tab.title = title;
    tab.sql = sql;
    selectTab(tab);
  } else {
    tab = addTab(title, sql);
  }
  if (tab) void run(tab, false);
}

function queryText(tab) {
  if (tab.id !== state.active) return tab.sql.trim();
  return editor.value.slice(editor.selectionStart, editor.selectionEnd).trim() || tab.sql.trim();
}

async function run(tab, explaining) {
  const sql = tab && queryText(tab);
  if (!state.ready || !sql || tab.pending) return;
  tab.pending = explaining ? "plan" : "query";
  const draft = tab.sql;
  if (!explaining) tab.execution = state.nextExecution++;
  tab.error = "";
  if (tab.id === state.active) {
    paintControls();
    paintResults();
  }
  let succeeded = false;
  try {
    const result = await postJson("/api/query", { sql: explaining ? `EXPLAIN ${sql}` : sql });
    if (explaining) {
      tab.plan = result;
      tab.view = "plan";
    } else {
      tab.result = result;
      tab.resultSource = draft;
      tab.plan = null;
      tab.page = 0;
      tab.metric = null;
      tab.view = "table";
      if (result.affectedRows !== null) void requestCatalog(true);
    }
    succeeded = true;
  } catch (error) {
    tab.error = error.message;
  } finally {
    tab.pending = "";
    if (!explaining) {
      state.history.unshift({ sql, date: new Date().toISOString(), title: tab.title, succeeded });
      state.history.length = Math.min(24, state.history.length);
      store();
    }
    if (tab.id === state.active) {
      paintControls();
      paintResults();
    }
  }
}

const numericType = (type) => type === "int64" || type === "double";
function format(value, type) {
  if (value === null) return "NULL";
  if (Array.isArray(value)) return JSON.stringify(value);
  if (type === "int64" && /^-?\d+$/.test(value)) return integerFormat.format(BigInt(value));
  if (typeof value === "number") {
    const magnitude = Math.abs(value);
    return magnitude !== 0 && (magnitude < 0.000001 || magnitude >= 1e15)
      ? value.toExponential(6) : numberFormat.format(value);
  }
  return String(value);
}

function empty(title, detail, isError = false) {
  const panel = element("div", isError ? "error-state" : "empty-state");
  panel.append(element("strong", "", title), element("p", "", detail));
  return panel;
}

function renderTable(tab) {
  const { columns, rows, truncated } = tab.result;
  tab.page = Math.min(tab.page, Math.max(0, Math.ceil(rows.length / state.pageSize) - 1));
  const start = tab.page * state.pageSize;
  const displayed = rows.slice(start, start + state.pageSize);
  const scroll = element("div", "table-scroll");
  scroll.tabIndex = 0;
  scroll.setAttribute("role", "region");
  scroll.setAttribute("aria-label", "Scrollable query result");
  const table = element("table", "result-table");
  table.setAttribute("aria-label", "Query result");
  const headings = table.createTHead().insertRow();
  const number = element("th", "row-number", "#");
  number.scope = "col";
  headings.append(number);
  for (const column of columns) {
    const heading = element("th", numericType(column.type) ? "numeric-heading" : "", column.name);
    heading.scope = "col";
    if (column.type) heading.append(element("small", "", column.type));
    headings.append(heading);
  }
  const body = table.createTBody();
  for (const [rowIndex, row] of displayed.entries()) {
    const tr = body.insertRow();
    tr.append(element("td", "row-number", integerFormat.format(start + rowIndex + 1)));
    for (const [columnIndex, value] of row.entries()) {
      const type = columns[columnIndex].type;
      const field = element("td", numericType(type) ? "numeric" : "");
      const formatted = format(value, type);
      const content = element("span", value === null ? "cell-value null-value" : "cell-value", formatted);
      content.title = value === null ? "SQL NULL" : String(value);
      field.append(content);
      tr.append(field);
    }
  }
  scroll.append(table);
  resultContent.append(scroll);
  if (rows.length === 0) {
    resultContent.append(empty("No matching rows", "The statement returned column headers only."));
    return;
  }
  $("results-footer").hidden = false;
  $("page-range").textContent = `${integerFormat.format(start + 1)}–${integerFormat.format(start + displayed.length)} of ${integerFormat.format(rows.length)}${truncated ? " preview rows" : " rows"}`;
  $("page-prev").disabled = tab.page === 0;
  $("page-next").disabled = start + displayed.length >= rows.length;
}

function chartShape(result) {
  if (!result?.rows.length) return null;
  const metrics = [];
  let dimension = -1;
  for (const [index, column] of result.columns.entries()) {
    if (numericType(column.type)) metrics.push(index);
    else if (dimension === -1 && column.type === "string") dimension = index;
  }
  return metrics.length ? { metrics, dimension } : null;
}

function renderChart(tab, shape) {
  const { columns, rows } = tab.result;
  const chart = element("div", "chart");
  const select = element("select");
  select.setAttribute("aria-label", "Chart metric");
  const metric = tab.metric ?? shape.metrics.at(-1);
  for (const index of shape.metrics) {
    const option = element("option", "", columns[index].name);
    option.value = String(index);
    select.append(option);
  }
  select.value = String(metric);
  select.addEventListener("change", () => {
    tab.metric = Number(select.value);
    paintResults();
    resultContent.querySelector("select")?.focus();
  });
  const label = element("label", "chart-label", "Metric");
  label.append(select);
  chart.append(label);
  const points = rows.slice(0, 18).map((row, index) => ({
    label: shape.dimension < 0 ? `Row ${index + 1}` : String(row[shape.dimension] ?? "NULL"),
    value: row[metric],
    numeric: row[metric] === null ? 0 : Number(row[metric]),
  }));
  const smallest = Math.min(0, ...points.map((point) => point.numeric));
  const largest = Math.max(0, ...points.map((point) => point.numeric));
  const scale = Math.max(Math.abs(smallest), Math.abs(largest), 1);
  const scaledMin = smallest / scale;
  const width = (largest / scale - scaledMin) || 1;
  for (const point of points) {
    const row = element("div", "chart-row");
    const caption = element("span", "", point.label);
    caption.title = point.label;
    const track = element("div", "chart-track");
    if (point.numeric !== 0) {
      const normalized = point.numeric / scale;
      const bar = element("div", `chart-bar${normalized < 0 ? " negative" : ""}`);
      bar.style.setProperty("--start", `${((Math.min(0, normalized) - scaledMin) / width) * 100}%`);
      bar.style.setProperty("--width", `${(Math.abs(normalized) / width) * 100}%`);
      track.append(bar);
    }
    track.setAttribute("aria-hidden", "true");
    row.append(caption, track, element("span", "", format(point.value, columns[metric].type)));
    chart.append(row);
  }
  if (rows.length > points.length) chart.append(element("p", "chart-note", `Showing the first ${points.length} result rows.`));
  resultContent.append(chart);
}

function paintResults() {
  const tab = activeTab();
  const shape = chartShape(tab?.result);
  const plan = tab?.view === "plan" ? tab.plan : null;
  const result = plan || tab?.result;
  const showPrompt = Boolean(tab?.result && tab.execution !== null && !plan && !tab.pending && !tab.error);
  $("output-prompt").hidden = !showPrompt;
  $("output-prompt").textContent = showPrompt ? `[${tab.execution}]:` : "";
  paintResultAge(tab);
  resultContent.replaceChildren();
  $("result-metrics").hidden = true;
  $("results-footer").hidden = true;
  $("result-panel").setAttribute("aria-busy", String(Boolean(tab?.pending)));
  $("export").disabled = Boolean(tab?.error || tab?.pending || plan || !tab?.result?.columns.length);
  for (const button of document.querySelectorAll("[data-view]")) {
    button.disabled = button.dataset.view === "plan" ? !tab?.plan :
      button.dataset.view === "chart" ? !shape : false;
    button.setAttribute("aria-pressed", String(button.dataset.view === (tab?.view || "table")));
  }
  if (tab?.pending) {
    resultContent.append(empty(tab.pending === "plan" ? "Preparing query plan" : "Running query",
      "Results appear when the engine finishes."));
    return;
  }
  if (tab?.error) {
    resultContent.append(empty("Query failed", tab.error, true));
    return;
  }
  if (!result) {
    resultContent.append(empty("Run a query to see results", "Import a CSV or open a sample query to get started."));
    return;
  }

  $("result-metrics").hidden = false;
  const count = integerFormat.format(result.rows.length);
  $("result-status").textContent = plan ? `${count} plan steps` : result.affectedRows !== null ?
    `${integerFormat.format(result.affectedRows)} rows affected` :
    `${result.truncated ? "First " : ""}${count} ${result.rows.length === 1 ? "row" : "rows"}`;
  $("elapsed").textContent = `${new Intl.NumberFormat(undefined, { maximumFractionDigits: 2 }).format(result.metrics.elapsedMs)} ms`;
  $("scanned").textContent = `${integerFormat.format(result.metrics.rowsScanned)} scanned`;
  const indexWork = $("index-work");
  const lists = result.metrics.vectorListsProbed ?? 0;
  indexWork.hidden = lists === 0;
  if (lists) {
    const tailRows = result.metrics.vectorTailRowsScanned ?? 0;
    const candidates = integerFormat.format(result.metrics.vectorCandidates) + " IVF candidates";
    indexWork.textContent = tailRows
      ? candidates + " · " + integerFormat.format(tailRows) +
        (tailRows === 1 ? " appended row scanned" : " appended rows scanned")
      : candidates;
    indexWork.title = integerFormat.format(lists) + " lists requested";
  }
  const bytes = result.metrics.storageBytesRead;
  const storage = $("storage-read");
  storage.hidden = !bytes;
  if (bytes) {
    const units = bytes < 1024 ? "B" : bytes < 1048576 ? "KiB" : "MiB";
    const divisor = units === "B" ? 1 : units === "KiB" ? 1024 : 1048576;
    storage.textContent = `${new Intl.NumberFormat(undefined, { maximumFractionDigits: 1 }).format(bytes / divisor)} ${units} read`;
    storage.title = `${integerFormat.format(bytes)} logical snapshot bytes read`;
  }
  if (plan) {
    const list = element("ol", "plan-list");
    for (const [step] of plan.rows) list.append(element("li", "", step));
    resultContent.append(list);
  } else if (result.affectedRows !== null) {
    resultContent.append(empty("Statement committed", `${integerFormat.format(result.affectedRows)} rows affected.`));
  } else if (tab.view === "chart" && shape) {
    renderChart(tab, shape);
  } else {
    renderTable(tab);
  }
}

function exportCsv() {
  const result = activeTab()?.result;
  if (!result?.columns.length) return;
  const csv = (value) => value === null ? "" : `"${(Array.isArray(value) ? JSON.stringify(value) : String(value)).replaceAll('"', '""')}"`;
  const content = [
    result.columns.map((column) => csv(column.name)).join(","),
    ...result.rows.map((row) => row.map(csv).join(",")),
  ].join("\r\n") + "\r\n";
  const url = URL.createObjectURL(new Blob([content], { type: "text/csv;charset=utf-8" }));
  const link = element("a");
  link.href = url;
  link.download = "stratum-results.csv";
  document.body.append(link);
  link.click();
  link.remove();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
  if (result.truncated) notify("Exported the displayed result set, up to the preview limit.");
}

let toastTimer;
function notify(message) {
  const toast = $("toast");
  toast.textContent = message;
  toast.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => { toast.hidden = true; }, 4500);
}

function showHistory() {
  const list = $("history-list");
  list.replaceChildren();
  if (!state.history.length) list.append(element("p", "", "Executed queries appear here."));
  for (const item of state.history) {
    const button = element("button", "history-entry");
    const when = new Date(item.date);
    const date = Number.isFinite(when.getTime()) ? dateFormat.format(when) : "";
    button.append(element("span", "", `${item.succeeded ? "Completed" : "Failed"} · ${date}`),
      element("pre", "", item.sql.slice(0, 4000)));
    button.type = "button";
    button.addEventListener("click", () => {
      $("history-dialog").close();
      if (addTab(item.title, item.sql)) editor.focus();
    });
    list.append(button);
  }
  $("history-dialog").showModal();
}

function setSidebar(open) {
  $("sidebar").classList.toggle("is-open", open);
  $("close-sidebar").hidden = !open;
  $("open-sidebar").setAttribute("aria-expanded", String(open));
}

let sampleRequest;
async function loadExample(key) {
  const example = examples[key];
  if (!example || !state.ready) return;
  try {
    if (!state.tables.includes("sales")) {
      sampleRequest ??= postJson("/api/sample", {}).then(async () => {
        await requestCatalog();
        notify("Sample sales table loaded.");
      }).finally(() => { sampleRequest = null; });
      await sampleRequest;
    }
    openAndRun(example.title, example.sql);
    setSidebar(false);
  } catch (error) {
    notify(error.message);
  }
}

async function importFile(event) {
  event.preventDefault();
  const file = $("csv-file").files[0];
  const name = $("table-name").value;
  const errorMessage = $("import-error");
  errorMessage.hidden = true;
  if (!file) return;
  if (file.size > 32 * 1024 * 1024) {
    errorMessage.textContent = "Choose a CSV file no larger than 32 MiB.";
    errorMessage.hidden = false;
    return;
  }
  const submit = $("import-submit");
  submit.disabled = true;
  submit.textContent = "Importing…";
  try {
    const parameters = new URLSearchParams({ table: name, text: $("import-text").checked ? "1" : "0" });
    const schema = $("import-schema").value.trim();
    if (schema) parameters.set("schema", schema);
    const data = await request(`/api/import?${parameters}`, {
      method: "POST",
      headers: { "Content-Type": "application/octet-stream" },
      body: file,
    });
    $("import-dialog").close();
    notify(`Imported ${integerFormat.format(data.rows)} rows into ${data.table}.`);
    await requestCatalog(true);
    openTable(data.table);
  } catch (error) {
    errorMessage.textContent = error.message;
    errorMessage.hidden = false;
  } finally {
    submit.disabled = false;
    submit.textContent = "Import table";
  }
}

function attachEvents() {
  let navigateAfterEscape = false;
  editor.addEventListener("input", editorInput);
  editor.addEventListener("scroll", syncScroll);
  editor.addEventListener("click", paintCursor);
  editor.addEventListener("keyup", paintCursor);
  editor.addEventListener("select", paintCursor);
  editor.addEventListener("keydown", (event) => {
    if (event.isComposing) return;
    if (event.key === "Enter" && event.shiftKey && !event.altKey && !event.ctrlKey && !event.metaKey) {
      event.preventDefault();
      if (!event.repeat) void run(activeTab(), false);
      return;
    }
    if (event.key === "Escape") {
      navigateAfterEscape = true;
      return;
    }
    if (event.key === "Tab" && !navigateAfterEscape && !event.altKey && !event.ctrlKey &&
        !event.metaKey && !event.shiftKey) {
      event.preventDefault();
      editor.setRangeText("  ", editor.selectionStart, editor.selectionEnd, "end");
      editorInput();
    }
    navigateAfterEscape = false;
  });
  editor.addEventListener("blur", () => { navigateAfterEscape = false; });
  document.addEventListener("keydown", (event) => {
    if (event.key === "Enter" && !event.isComposing && (event.ctrlKey || event.metaKey) &&
        !document.querySelector("dialog[open]")) {
      event.preventDefault();
      if (!event.repeat) void run(activeTab(), false);
    }
    if (event.key === "Escape" && $("sidebar").classList.contains("is-open")) setSidebar(false);
  });
  $("run-query").addEventListener("click", () => { void run(activeTab(), false); });
  $("explain-query").addEventListener("click", () => { void run(activeTab(), true); });
  $("new-query").addEventListener("click", () => { if (addTab()) editor.focus(); });
  $("refresh-tables").addEventListener("click", () => { void requestCatalog(true); });
  $("filter-tables").addEventListener("input", paintCatalog);
  $("open-sidebar").addEventListener("click", () => setSidebar(true));
  $("close-sidebar").addEventListener("click", () => setSidebar(false));
  $("show-history").addEventListener("click", showHistory);
  $("export").addEventListener("click", exportCsv);
  $("show-import").addEventListener("click", () => {
    $("import-form").reset();
    $("import-error").hidden = true;
    $("import-dialog").showModal();
  });
  $("import-form").addEventListener("submit", (event) => { void importFile(event); });
  $("csv-file").addEventListener("change", () => {
    const file = $("csv-file").files[0];
    if (!file || $("table-name").value) return;
    const name = file.name.replace(/\.csv$/i, "").toLowerCase().replace(/[^a-z0-9_]+/g, "_")
      .replace(/^[^a-z_]+/, "").slice(0, 63);
    $("table-name").value = name || "imported_table";
  });
  for (const button of document.querySelectorAll("[data-close]")) {
    button.addEventListener("click", () => $(button.dataset.close).close());
  }
  for (const button of document.querySelectorAll("[data-example]")) {
    button.addEventListener("click", () => { void loadExample(button.dataset.example); });
  }
  for (const button of document.querySelectorAll("[data-view]")) {
    button.addEventListener("click", () => {
      const tab = activeTab();
      if (!tab) return;
      tab.view = button.dataset.view;
      paintResults();
    });
  }
  $("page-size").addEventListener("change", () => {
    state.pageSize = Number($("page-size").value);
    const tab = activeTab();
    if (tab) tab.page = 0;
    paintResults();
  });
  $("page-prev").addEventListener("click", () => { activeTab().page--; paintResults(); });
  $("page-next").addEventListener("click", () => { activeTab().page++; paintResults(); });
  window.addEventListener("pagehide", store);
}

async function start() {
  attachEvents();
  paintControls();
  try {
    const status = await request("/api/status");
    state.workspace = status.workspace;
    state.ready = true;
    $("database-name").textContent = status.database || "Local workspace";
    $("database-name").title = status.database;
    $("connection-text").textContent = "Local engine";
    $("engine-version").textContent = `v${status.version}`;
    const restored = restore();
    if (!restored) state.tabs.push(makeTab("", ""));
    selectTab(activeTab() || state.tabs[0]);
    await requestCatalog();
    if (!restored && status.demo && state.tables.includes("sales")) {
      state.openTables.add("sales");
      paintCatalog();
      void requestSchema("sales");
      openAndRun(examples.regions.title, examples.regions.sql);
    }
  } catch (error) {
    $("connection-text").textContent = "Disconnected";
    $("connection-text").parentElement.classList.add("is-offline");
    $("database-name").textContent = "Unavailable";
    resultContent.replaceChildren(empty("Local engine unavailable", error.message, true));
  }
}

void start();
