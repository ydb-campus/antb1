// Run the unmodified offline script, including the byte-range reader and its event handlers.
// Only the DOM is simulated. No browser, network, external fixtures or dependencies are needed.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import test from "node:test";
import { Script } from "node:vm";

const html = readFileSync(new URL("../../planner_trace/viewer.html", import.meta.url), "utf8");
const script = new Script(html.match(/<script>([\s\S]*?)<\/script>/)[1], {filename:"viewer.html"});

class Element {
  children = [];
  className = "";
  dataset = {};
  style = {};
  attributes = {};
  value = "";
  text = "";
  clientHeight = 600;
  offsetHeight = 20;
  classList = {
    toggle: (name, on) => {
      const classes = new Set(this.className.split(" ").filter(Boolean));
      if (on) classes.add(name);
      else classes.delete(name);
      this.className = [...classes].join(" ");
    },
  };
  constructor(tag) { this.tag = tag; }
  setAttribute(name, value) { this.attributes[name] = String(value); }
  set innerHTML(_) { assert.fail("Trace data must be rendered as text"); }
  get textContent() { return this.text + this.children.map(x => x.textContent).join(""); }
  set textContent(value) { this.replaceChildren(); this.text = String(value); }
  append(...nodes) { this.children.push(...nodes); }
  replaceChildren(...nodes) {
    this.text = "";
    this.children = nodes;
    if (this.tag === "select") this.value = nodes[0]?.value ?? "";
  }
  getBoundingClientRect() { return {top:0}; }
  descendants() { return this.children.flatMap(x => [x, ...x.descendants()]); }
  querySelectorAll(selector) {
    const matches = {
      '[aria-current="true"]': x => x.attributes["aria-current"] === "true",
      "tr.active": x => x.tag === "tr" && x.className === "active",
      "[data-node]": x => x.dataset.node !== undefined,
    };
    return this.descendants().filter(matches[selector]);
  }
  querySelector(selector) { return this.querySelectorAll(selector)[0] ?? null; }
}

class Option extends Element {
  constructor(name, value) {
    super("option");
    this.textContent = name;
    this.value = String(value);
  }
}

function viewer() {
  const elements = new Map();
  for (const [,tag,id] of html.matchAll(/<(\w+)\b[^>]*\sid="([^"]+)"/g)) elements.set(id, new Element(tag));
  const $ = id => elements.get(id);
  for (const [,value,name] of html.matchAll(/<button value="([^"]+)">([^<]+)<\/button>/g)) {
    $("tabs").append(Object.assign(new Element("button"), {value, textContent:name}));
  }
  const document = {
    getElementById: $,
    createElement: tag => new Element(tag),
    createElementNS: (_,tag) => new Element(tag),
  };
  const clipboard = [];
  const page = {document, Option, TextDecoder, navigator:{clipboard:{writeText:value => clipboard.push(value)}}};
  script.runInNewContext(page);
  return {$, clipboard, load: data => page.load(new File([data], "test.jsonl"))};
}

function button(root, name) {
  const b = root.descendants().find(x => x.tag === "button" && x.textContent === name);
  assert.ok(b, "Missing button " + name);
  return b;
}

function labeled(root, label) {
  const x = root.descendants().find(x => x.attributes["aria-label"] === label);
  assert.ok(x, "Missing control " + label);
  return x;
}

function choose(select, value) {
  assert.ok(select.children.some(x => x.value === value), "Missing option " + value);
  select.value = value;
  return select.onchange();
}

function trace(rows, {query = 1, attempt = 1, full = 0, dropped = 0} = {}) {
  const start = {phase:"statement", rule:"start", reason:"requested", evidence:{full}};
  const finish = {phase:"statement", rule:"finish", reason:dropped ? "truncated" : "completed", evidence:{dropped}};
  return [start, ...rows, finish].map((row, i) => JSON.stringify({
    version:1, query_id:query, try_id:attempt, event_id:i + 1,
    outcome:"applied", evidence:{}, ...row,
  })).join("\n");
}

test("query and try byte ranges, stale reads and split UTF-8 records", async () => {
  const {$, load} = viewer();
  const pass = {phase:"logical", rule:"unnest", reason:"changed", step:1};
  const data = [
    trace([pass], {query:2, full:1}),
    trace([{...pass, rule:"prune", step:11}], {query:2, attempt:2}),
    trace([pass], {query:3}),
  ].join("\r\n");
  // Start a multi-byte character on the final byte of a 1 MiB read.
  const prefix = '{"padding":"';
  const split = prefix + " ".repeat(1024 * 1024 - 1 - prefix.length) + '界",' + data.slice(1);
  const old = load(trace([], {query:99}));
  await load(split);
  await old;
  assert.equal($("message").textContent, "");
  assert.equal($("privacy").textContent, "Full detail · private");
  assert.match($("timeline").textContent, /unnest/);
  await choose($("attempt"), "2");
  assert.match($("timeline").textContent, /prune/);
  assert.doesNotMatch($("timeline").textContent, /unnest/);
  await choose($("query"), "3");
  assert.equal($("attempt").children.length, 1);
  assert.equal($("attempt").value, "1");
  assert.doesNotMatch($("privacy").textContent, /private/);
});

test("timeline pagination and combined filters navigate to the right event", async () => {
  const {$, load} = viewer();
  const rewrite = {phase:"rewrite", rule:"identity", reason:"zero_preserves_null"};
  const rows = Array.from({length:61}, () => rewrite);
  rows[60] = {...rewrite, outcome:"rejected", reason:"unsafe"};
  await load(trace(rows));
  assert.equal($("matches").textContent, "63 shown");
  button($("pages"), "Next →").onclick();
  assert.match($("pages").textContent, /61–63 of 63/);
  choose($("phase"), "phase/rewrite");
  $("outcome").value = "rejected";
  $("outcome").onchange();
  assert.equal($("matches").textContent, "1 shown");
  $("filter").value = "#61";
  $("filter").oninput();
  assert.match($("timeline").textContent, /No events/);
  $("filter").value = "#62";
  $("filter").oninput();
  $("timeline").children[0].onclick();
  assert.match($("right").textContent, /Event 62 · rewrite.*unsafe/);
});

test("before and after snapshots retain shared inputs and private labels as text", async () => {
  const {$, load} = viewer();
  const detail = "<em>private & name</em>";
  const node = (node_id, kind, inputs, extra = {}) => ({
    phase:"snapshot", rule:"node", reason:"defined", node_id, node:{kind, inputs, columns:[7], ...extra},
  });
  await load(trace([
    node(1, "Scan", [], {detail}), node(2, "Filter", [1]), node(3, "Join", [1,1], {join:"LEFT", build:"right"}),
    {phase:"logical", rule:"unnest", reason:"changed", step:1, before:2, after:3, node_id:3},
  ], {full:1}));
  choose($("phase"), "steps");
  assert.equal($("matches").textContent, "1 shown");
  const rows = $("content").querySelectorAll("[data-node]");
  assert.match(rows[0].className, /removed/);
  assert.match(rows[2].className, /added/);
  assert.match(rows.at(-1).textContent, /shared/);
  button($("right"), "Input #1").onclick();
  assert.match($("right").textContent, /Logical node #1.*Columns7/);
  const label = $("right").descendants().find(x => x.tag === "pre");
  assert.equal(label.textContent, detail);
  assert.equal(label.children.length, 0);
});

function snapshot(node_id, kind, inputs, columns, extra = {}) {
  return {phase:"snapshot", rule:"node", reason:"defined", node_id, node:{kind, inputs, columns, ...extra}};
}
const pass = (before,after,rule = "prune") =>
  ({phase:"logical", rule, reason:"changed", step:11, before, after, node_id:after});

const stableId = (kind, digit) => kind + ":v1:" + digit.repeat(32);
const stableNode = (id,kind,inputs,digit) => snapshot(id,kind,inputs,[],{stable_id:stableId(kind,digit)});

test("wide UNION ALL replaces input pages and preserves absolute input positions", async () => {
  const {$, load} = viewer();
  const ids = Array.from({length:100},(_,i) => i+1);
  const panel = $("right"), scan = stableId("Scan","a"), union = stableId("UnionAll","b");
  for (const full of [1,0]) {
    const scans = ids.map(id => snapshot(id,"Scan",[],[],full ? {stable_id:scan} : {}));
    const root = snapshot(101,"UnionAll",ids,[],full ? {stable_id:union} : {});
    await load(trace([...scans,root,pass(1,101,"unnest")],{full}));
    const caption = id => full ? "Input " + (id-1) + " · #" + id : "Input #" + id;
    function checkPage(start) {
      const visible = panel.descendants().filter(x => x.tag === "button" && x.textContent.startsWith("Input "));
      const expected = ids.slice(start,start+40);
      assert.deepEqual(visible.map(x => x.textContent),expected.map(caption));
      assert.equal(panel.descendants().filter(x => x.tag === "code" && x.textContent === scan).length,
                   full ? expected.length : 0);
      assert.equal(button(panel,"← Prev").disabled,start === 0);
      assert.equal(button(panel,"Next →").disabled,start === 80);
    }
    checkPage(0);
    for (const [action,start] of [["Next →",40],["Next →",80],["← Prev",40],["Next →",80]]) {
      button(panel,action).onclick();
      checkPage(start);
    }
    button(panel,caption(88)).onclick();
    assert.match(panel.textContent,/Logical node #88Scan/);
    if (full) assert.ok(panel.textContent.includes(scan + "~" + union + "/87"));
    else assert.doesNotMatch(panel.textContent,/Stable ID|:v1:/);
  }
});

test("stable IDs are searchable and duplicate selectors start at the nearest unique ancestor", async () => {
  const {$, load, clipboard} = viewer();
  const scan = stableId("Scan","a"), join = stableId("Join","c");
  await load(trace([
    stableNode(1,"Scan",[],"a"), stableNode(2,"Filter",[1],"b"),
    stableNode(3,"Scan",[],"a"), stableNode(4,"Filter",[3],"b"),
    stableNode(5,"Join",[2,4],"c"), stableNode(6,"Project",[5],"d"), pass(1,6,"unnest"),
    {phase:"rewrite",rule:"scan_columns",reason:"all_required",node_id:3},
  ],{full:1}));
  const panel = $("right"), main = $("content");
  assert.ok(panel.textContent.includes(join));
  button(panel,"Input 0 · #5").onclick();
  button(panel,"Input 1 · #4").onclick();
  assert.ok(panel.textContent.includes(scan));
  button(panel,"Input 0 · #3").onclick();
  assert.match(panel.textContent,/Ambiguous in root #6 · 2 occurrences/);
  const selector = scan + "~" + join + "/1/0";
  assert.ok(panel.textContent.includes(selector));
  for (const b of panel.descendants().filter(x => x.tag === "button" && x.textContent === "Copy")) {
    await b.onclick();
  }
  assert.deepEqual(clipboard,[scan,selector]);
  // The same scan owner occurs in the before and after trees.
  const rows = main.querySelectorAll("[data-node]").filter(x => x.dataset.node === 1);
  rows[0].onclick();
  assert.match(panel.textContent,/Unique in root #1/);
  assert.doesNotMatch(panel.textContent,/Selector for/);
  rows[1].onclick();
  assert.ok(panel.textContent.includes(scan + "~" + join + "/0/0"));
  $("filter").value = scan;
  $("filter").oninput();
  assert.equal($("matches").textContent,"3 shown");
  assert.match($("timeline").textContent,/node #1 Scan.*node #3 Scan.*scan_columns/);
  choose($("phase"),"phase/rewrite");
  assert.equal($("matches").textContent,"1 shown");
});

test("a path sibling leaves duplicate scans addressable beneath their unique join", async () => {
  const {$, load} = viewer();
  const scan = stableId("Scan","a"), join = stableId("Join","b");
  const named = [stableNode(1,"Scan",[],"a"),stableNode(2,"Scan",[],"a")];
  const path = snapshot(4,"Scan",[],[],{stable_id:null});
  const root = inputs => snapshot(5,"UnionAll",inputs,[],{stable_id:null});
  await load(trace([...named,stableNode(3,"Join",[1,2],"b"),path,root([3,4]),pass(5,5)],{full:1}));
  choose($("phase"),"steps");
  $("timeline").children[0].onclick();
  const panel = $("right");
  assert.match(panel.textContent,/Stable IDunavailable/);
  button(panel,"Input #3").onclick();
  assert.match(panel.textContent,/Unique in root #5/);
  button(panel,"Input 1 · #2").onclick();
  assert.match(panel.textContent,/Ambiguous in root #5 · 2 occurrences/);
  assert.ok(panel.textContent.includes(scan + "~" + join + "/1"));
  $("filter").value = scan;
  $("filter").oninput();
  assert.equal($("matches").textContent,"0 shown"); // No pass is rooted at the scan.
  choose($("phase"),"all");
  assert.equal($("matches").textContent,"2 shown");

  // Neither scan has an addressable ancestor if the join is removed.
  await load(trace([...named,path,root([1,2,4]),pass(5,5)],{full:1}));
  choose($("phase"),"steps");
  $("timeline").children[0].onclick();
  button(panel,"Input #1").onclick();
  assert.match(panel.textContent,/Ambiguous in root #5 · 2 occurrences/);
  assert.doesNotMatch(panel.textContent,/Selector for|~null/);
});

test("stable selectors count shared paths and never follow a missing input into a different attempt", async () => {
  const {$, load} = viewer();
  const scan = stableId("Scan","1"), join = stableId("Join","2");
  const first = [stableNode(1,"Scan",[],"1"),stableNode(2,"Join",[1,1],"2"),pass(1,2)];
  const second = [stableNode(3,"Filter",[1],"3"),pass(3,3)];
  await load(trace([
    ...first.map(e => ({...e,attempt_id:1})), ...second.map(e => ({...e,attempt_id:2})),
  ],{full:1}));
  const panel = $("right");
  button(panel,"Input 1 · #1").onclick();
  assert.ok(panel.textContent.includes(scan + "~" + join + "/1"));
  assert.ok(!panel.textContent.includes(join + "/0"));
  choose($("phase"),"steps");
  $("timeline").children.at(-1).onclick();
  assert.match(panel.textContent,/complete tree.*Input 0 · #1 unavailable/);
  assert.ok(!panel.textContent.includes(scan));
  assert.doesNotMatch(panel.textContent,/Unique in root|Selector for/);
});

test("anonymous, older, malformed and incomplete trees cannot supply stable selectors", async () => {
  const {$, load} = viewer();
  const leaf = stableNode(1,"Scan",[],"1"), root = stableNode(2,"Join",[1,1],"2");
  for (const full of [0,"0"]) {
    await load(trace([leaf,root,pass(1,2)],{full}));
    assert.doesNotMatch($("right").textContent,/Stable ID|:v1:/);
    assert.doesNotMatch($("privacy").textContent,/private/);
  }
  for (const child of [snapshot(1,"Scan",[],[]),stableNode(1,"Filter",[1],"a")]) {
    await load(trace([child,root,pass(1,2)],{full:1}));
    assert.match($("right").textContent,/complete tree/);
    assert.doesNotMatch($("right").textContent,/Unique in root|Selector for/);
  }
  await load(trace([snapshot(1,"Scan",[],[],{stable_id:stableId("Join","a")}),root,pass(1,2)],{full:1}));
  assert.match($("message").textContent,/Partial view/);
  assert.doesNotMatch($("right").textContent,/Unique in root|Selector for/);
});

test("pruning compares column IDs across rebuilt and shared scans below an unchanged schema", async () => {
  const {$, load} = viewer();
  const scan = (node,idList) => snapshot(node,"Scan",[],idList,{
    relation:"<stock>", definitions:idList.map(id => ({id, name:id === 2 ? "spare" : "sku", type:"INT", sources:[]})),
  });
  await load(trace([
    scan(1,[1,2]), scan(2,[3]), snapshot(3,"Join",[1,2],[1,2,3]),
    snapshot(4,"Project",[3],[1]), scan(5,[1]), snapshot(6,"Join",[2,5],[3,1]),
    snapshot(7,"Project",[6],[1]), pass(4,7),
    // A shared producer should only count once.
    snapshot(8,"Join",[2,2],[3]), pass(8,8),
  ], {full:1}));
  const main = $("content"), summary = "Scan columns 3 → 2 · 1 pruned";
  assert.ok(main.textContent.includes(summary));
  button(main,"Compare columns →").onclick();
  const filter = labeled(main,"Scan column changes");
  choose(filter,"kept");
  assert.doesNotMatch(main.textContent,/spare/);
  assert.match(main.textContent,/sku<stock>INTScan #1Scan #5/);
  choose(filter,"pruned");
  assert.match(main.textContent,/spare<stock>INTScan #1Pruned/);
  assert.doesNotMatch(main.textContent,/sku/);
  button(main,"Scan #1").onclick();
  assert.match(main.textContent,/Scan #1 · 2 output columns/);
  const picked = main.descendants().find(x => x.className === "picked");
  assert.match(picked.textContent,/2Prunedspare/);
  button(main,summary).onclick();
  button(main,"Scan #5").onclick();
  assert.match(main.textContent,/Scan #5 · 1 output/);
  assert.doesNotMatch(main.textContent,/spare/);
  choose($("phase"),"steps");
  $("timeline").children.at(-1).onclick();
  assert.match(main.textContent,/Scan columns 1 → 1 · 0 pruned/);
});

test("column links follow local definitions and input IDs through projections and filters", async () => {
  const {$, load} = viewer();
  const ids = Array.from({length:42},(_,i) => i+1);
  const scan = (node,relation) => snapshot(node,"Scan",[],ids,{relation, definitions:ids.map(
    id => ({id, name:"<item" + id + ">", type:"INT", sources:[]})
  )});
  await load(trace([
    scan(1,"stock"), snapshot(2,"Filter",[1],ids,{needed_above:[42]}),
    snapshot(3,"Project",[2],[51],{definitions:[{id:51,name:"value",type:"INT",sources:[42]}]}),
    snapshot(4,"Filter",[3],[51],{needed_above:[]}), scan(5,"other"),
    pass(5,4,"unnest"),
  ], {full:1}));
  const main = $("content");
  button($("right"),"Inspect columns →").onclick();
  assert.match(main.textContent,/0 required above.*valueFrom#42 · stock\.<item42>INTProject #3No/);
  assert.doesNotMatch(main.textContent,/other/);
  button(main,"Project #3").onclick();
  assert.match(main.textContent,/Project #3 · 1 output/);
  assert.doesNotMatch(main.textContent,/Required above/);
  button(main,"#42 · stock.<item42>").onclick();
  assert.match(main.textContent,/Scan #1 · 42 output columns.*41–42 of 42/);
  assert.match(main.descendants().find(x => x.className === "picked").textContent,/<item42>/);
  button(main,"← Prev").onclick();
  assert.match(main.textContent,/1–40 of 42/);
  button(main,"← Plan changes").onclick();
  main.querySelectorAll("[data-node]").find(x => x.dataset.node === 2).onclick();
  button($("tabs"),"Columns").onclick();
  assert.match(main.textContent,/1 required above/);
  button(main,"Next →").onclick();
  assert.match(main.textContent,/<item41>stockINTScan #1No.*<item42>stockINTScan #1Yes/);
});

test("anonymous and older snapshots resolve only unambiguous definitions and tolerate missing inputs", async () => {
  const {$, load} = viewer(), main = $("content");
  await load([
    trace([snapshot(1,"Scan",[],[1]),snapshot(2,"Filter",[1],[1]),pass(1,2,"unnest")],{full:1}),
    trace([snapshot(1,"Scan",[],[1],{definitions:[{id:1,type:"TEXT",sources:[]}]}),
      snapshot(2,"Join",[1,9],[1]),pass(2,1)],{query:2}),
    trace([snapshot(1,"Scan",[],[1]),snapshot(2,"Scan",[],[1]),
      snapshot(3,"Join",[1,2],[1]),pass(1,3)],{query:3}),
    trace([snapshot(1,"Filter",[1],[1]),pass(9,1)],{query:4}),
  ].join("\n"));
  button($("tabs"),"Columns").onclick();
  assert.match(main.textContent,/Scan #1.*older or incomplete/);
  await choose($("query"),"2");
  assert.doesNotMatch(main.textContent,/Compare columns/);
  button($("tabs"),"Columns").onclick();
  assert.match(main.textContent,/complete trees.*--trace-full.*TEXT/);
  for (const q of ["3","4"]) {
    await choose($("query"),q);
    button($("tabs"),"Columns").onclick();
    assert.match(main.textContent,/complete trees.*Unknown/);
    assert.doesNotMatch(main.textContent,/TEXT/);
  }
});

test("correlated links only use enclosing dependent joins with one unambiguous outer definition", async () => {
  const {$, load} = viewer(), main = $("content");
  const outer = (id,relation) => snapshot(id,"Scan",[],[1],{relation,
    definitions:[{id:1,name:"key",type:"INTEGER",sources:[]}]});
  const rows = [
    outer(1,"stock"), snapshot(2,"Scan",[],[2]),
    snapshot(3,"Compute",[2],[2,3],{definitions:[{id:3,name:"test",type:"BOOLEAN",sources:[1,2]}]}),
    snapshot(4,"DependentJoin",[1,3],[1]), outer(5,"other"),
    snapshot(6,"DependentJoin",[5,3],[1]),
  ];
  for (const [before,after,linked] of [[4,5,true],[4,6,false],[3,5,false]]) {
    await load(trace([...rows,pass(before,after,"unnest")],{full:1}));
    main.querySelectorAll("[data-node]").find(x => x.dataset.node === 3).onclick();
    button($("tabs"),"Columns").onclick();
    if (linked) {
      button(main,"Outer #1 · stock.key").onclick();
      assert.match(main.textContent,/Scan #1 · 1 output column/);
    } else assert.match(main.textContent,/#1 · unresolved/);
    assert.doesNotMatch(main.textContent,/other/);
  }
});

test("malformed column metadata leaves a visible gap without inventing a pruning result", async () => {
  const {$, load} = viewer();
  for (const extra of [{relation:[]}, {definitions:[null]}, {needed_above:["1"]},
    {definitions:[{id:1,type:"INT",sources:["invalid"]}]}]) {
    await load(trace([snapshot(1,"Scan",[],[1],extra),snapshot(2,"Scan",[],[]),pass(1,2)]));
    assert.match($("message").textContent,/Partial view/);
    assert.doesNotMatch($("content").textContent,/Compare columns/);
    button($("tabs"),"Columns").onclick();
    assert.match($("content").textContent,/complete trees.*No output columns/);
  }
});

test("directed hyperedges and candidates are scoped by attempt, trial and region", async () => {
  const {$, load} = viewer();
  const search = (rule, reason, evidence, extra = {}) => ({
    phase:"dphyp", attempt_id:1, trial_id:1, region_id:1, rule, reason, evidence, ...extra,
  });
  const maxCost = "9223372036854775807";
  const data = trace([
    ...[1,2,4].map(mask => search("vertex", "input", {mask}, {node_id:mask})),
    search("hyperedge", "operator_bundle", {left:5, right:2, kind:1, predicate:0}),
    search("memo", "insert", {set:5, candidate:1, cost:5}),
    search("memo", "insert", {set:7, left:5, right:2, candidate:2, left_candidate:1, cost:10}),
    search("memo", "dominated", {set:7, left:5, right:2, candidate:3, dominated_by:2, cost:"MAX"},
      {outcome:"rejected"}),
    search("winner", "best_memo_entry", {candidate:2, cost:10}),
    search("region", "retained", {initial_cost:"MAX", best_cost:10}),
    search("region", "ineligible", {}, {trial_id:2}),
  ]).replaceAll('"MAX"', maxCost);
  await load(data);
  const main = $("content");
  assert.ok(main.textContent.includes("Cost " + maxCost + " → 10"));
  const paths = main.descendants().filter(x => x.tag === "path").map(x => x.attributes.d);
  assert.deepEqual(paths.map(x => x.split(" ")[0]), ["M132","M378","M132"]);
  labeled(main, "LEFT 0 →").onclick();
  assert.match($("right").textContent, /operator_bundle.*left5right2/);
  choose(labeled(main, "Candidate outcomes"), "rejected");
  assert.match(main.textContent, /AC \| Bdominated9223372036854775807/);
  button(main, "#8").onclick();
  button($("right"), "dominated by 2").onclick();
  assert.match($("right").textContent, /Event 7 · dphyp.*insert/);
  assert.equal(labeled(main, "Candidate outcomes").value, "");
  button($("right"), "left candidate 1").onclick();
  assert.match($("right").textContent, /Event 6 · dphyp.*insert/);
  button(main, "Memo winner").onclick();
  button($("right"), "candidate 2").onclick();
  assert.match($("right").textContent, /Event 7 · dphyp.*insert/);
  choose(labeled(main, "Join region"), "1/2/1");
  assert.match(main.textContent, /ineligible/);
  assert.doesNotMatch(main.textContent, /Alternatives/);
});

test("logical descent and retry do not link to physical operators before execution", async () => {
  const {$, load} = viewer();
  await load(trace([
    {phase:"unnest", rule:"descent", reason:"independent_having", evidence:{operator_id:1}},
    {phase:"unnest", rule:"retry", reason:"domain_succeeded"},
    {phase:"physical", rule:"operator", reason:"Scan", evidence:{operator_id:1}},
  ]));
  choose($("phase"), "retry");
  assert.equal($("matches").textContent, "1 shown");
  choose($("phase"), "phase/unnest");
  $("timeline").children[0].onclick();
  assert.doesNotMatch($("right").textContent, /Operator 1 · run 0/);
  button($("tabs"), "Execution").onclick();
  assert.doesNotMatch($("content").textContent, /↻ domain succeeded/);
  button($("content"), "#1 Scan").onclick();
  assert.match($("right").textContent, /Operator 1 · run 0/);
  assert.doesNotMatch($("right").textContent, /descent/);
});

test("execution retries follow the next run and never merge reused operator IDs", async () => {
  const {$, load} = viewer();
  const op = (run_id, actual_rows) => [
    {phase:"physical", rule:"operator", reason:"Scan", run_id, evidence:{operator_id:1}},
    {phase:"runtime", rule:"cardinality", reason:"join_output", run_id, evidence:{operator_id:1, actual_rows}},
  ];
  const retry = (rule, reason, outcome = "applied") => ({
    phase:"runtime", rule, reason, outcome, run_id:1, evidence:{operator_id:1},
  });
  await load(trace([
    ...op(1, 0), retry("guard_retry", "original"), retry("decode_retry", "output_started", "rejected"),
    retry("retry_task", "alone"),
    {phase:"execution", rule:"run", reason:"out_of_memory", outcome:"failed", run_id:1},
    {phase:"execution", rule:"retry", reason:"saved_plan"},
    ...op(2, 91), {phase:"execution", rule:"run", reason:"completed", run_id:2},
  ]));
  choose($("phase"), "retry");
  assert.equal($("matches").textContent, "5 shown");
  const main = $("content");
  assert.doesNotMatch(main.textContent, /↻ output started/);
  button(main, "↻ saved plan").onclick();
  button(main, "91").onclick();
  assert.match($("right").textContent, /Operator 1 · run 2/);
  button(main, "Run 1 · out of memory").onclick();
  button(main, "0").onclick();
  assert.match($("right").textContent, /Operator 1 · run 1/);
});

test("the 2 MiB limit is exclusive for buffered and final records", async () => {
  const {$, load} = viewer();
  const limit = 2 * 1024 * 1024;
  const [start, finish] = trace([]).split("\n");
  // ASCII padding counts in bytes. The newline after the first valid record
  // aligns the second record with the next 1 MiB read.
  const first = start.padEnd(limit - 1) + "\n";
  await load(first + finish.padEnd(limit - 1));
  assert.equal($("message").textContent, "");
  assert.equal($("workspace").hidden, false);
  for (const data of [start.padEnd(limit) + "\n" + finish, first + finish.padEnd(limit)]) {
    await load(data);
    assert.equal($("workspace").hidden, true);
    assert.match($("message").textContent, /^Cannot read/);
  }
});

test("incomplete and malformed traces warn without echoing private input", async () => {
  const {$, load} = viewer();
  await load("private\n" + trace([], {dropped:17}));
  assert.match($("message").textContent, /1 malformed.*17 events dropped/);
  assert.doesNotMatch($("message").textContent, /private/);
  await load(trace([]).split("\n")[0]);
  assert.match($("message").textContent, /Missing finish/);
  await load(trace([]).replace('"event_id":2', '"event_id":3'));
  assert.match($("message").textContent, /Partial view/);
  const oversized = trace([{phase:"snapshot", rule:"node", reason:"defined", node_id:1,
    node:{kind:"Scan", inputs:[], columns:[], detail:"x".repeat(2 * 1024 * 1024)}}]);
  for (const bad of ["private", new Uint8Array([0xff]), trace([]).replaceAll('"version":1', '"version":2'), oversized]) {
    await load(bad);
    assert.equal($("workspace").hidden, true);
    assert.match($("message").textContent, /^Cannot read/);
  }
});
