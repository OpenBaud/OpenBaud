/* Deterministic V8/source benchmarks; not a browser layout or navigation timing. */
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const { performance } = require("node:perf_hooks");
const root = path.resolve(__dirname, "..");
const file = process.argv[2] ? path.resolve(process.argv[2]) : path.join(root, "web/app.js");
const source = fs.readFileSync(file, "utf8");
const begin = source.indexOf("function esc(");
const end = source.indexOf("function mdBlock(");
if (begin < 0 || end < begin) throw new Error("Markdown entry points missing");
const context = vm.createContext({markdownit:require("../web/markdown-it.min.js")});
new vm.Script(source.slice(begin, end)).runInContext(context);
const cases = {
  ordinary: "# Example\n\nA **bold** response with a [link](https://example.com/docs).\n\n- one\n- two\n\n```c\nint main(void) { return 0; }\n```\n",
  brackets8k: "[".repeat(8192),
  brackets16k: "[".repeat(16384),
  malformedUrls: "[x](https://".repeat(1200),
  manyRows: ("| Name | Value |\n| --- | --- |\n" + "| a | b |\n".repeat(1200)),
};
const result = {runtime:process.version, kind:"V8 VM / no browser", sourceBytes:Buffer.byteLength(source), cases:{}};
const compileTimes = [];
for(let i=0;i<15;i++){
  const start=performance.now();new vm.Script(source+"\n// compile sample "+i);compileTimes.push(performance.now()-start);
}
const median = values => values.sort((a,b)=>a-b)[Math.floor(values.length/2)];
result.compileUniqueSourceMedianMs=+median(compileTimes).toFixed(3);
for(const [name, input] of Object.entries(cases)){
  context.input=input;
  const script=new vm.Script("md(input)");
  const times=[];let output="";
  for(let i=0;i<5;i++){
    const start=performance.now();output=script.runInContext(context,{timeout:4000});times.push(performance.now()-start);
  }
  result.cases[name]={inputChars:input.length,outputChars:output.length,medianMs:+median(times).toFixed(3)};
}
console.log(JSON.stringify(result,null,2));
