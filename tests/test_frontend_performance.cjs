/* A hard VM deadline catches pathological parser backtracking without hanging CI. */
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const file=process.argv[2] ? path.resolve(process.argv[2]) : path.join(__dirname,"../web/app.js");
const source=fs.readFileSync(file,"utf8");
const begin=source.indexOf("function esc("),end=source.indexOf("function mdBlock(");
assert.ok(begin>=0 && end>begin);
const context=vm.createContext({markdownit:require("../web/markdown-it.min.js")});
new vm.Script(source.slice(begin,end)).runInContext(context);
for(const [name,input] of Object.entries({
  unmatchedBrackets:"[".repeat(65536),
  incompleteLinks:"[x](https://".repeat(5000),
  unclosedCode:"`"+"<script>".repeat(8192),
})){
  context.input=input;
  const output=new vm.Script("md(input)").runInContext(context,{timeout:1000});
  assert.equal(typeof output,"string");
  assert.ok(!output.includes("<script>"));
  console.log("PASS bounded Markdown parse: "+name);
}
