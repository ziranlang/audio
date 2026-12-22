// Volume and duration stay readable on systems that write 1,5 instead of 1.5.
import { print, service } from "ziran";
import { set_number_locale } from "./locale.c";

const found = ["de_DE.UTF-8", "es_PY.UTF-8", "es_ES.UTF-8", "fr_FR.UTF-8"].find(
  (name) => set_number_locale(name) === name
);
if (!found) {
  throw new Error("this test needs an installed locale with a decimal comma");
}
const audio = service("audio");

function expect(request: object, name: string, value: number): void {
  const reply = audio(JSON.stringify(request))!;
  if (JSON.parse(reply)[name] !== value) {
    throw new Error(`${found}: expected ${name} ${value}, got ${reply}`);
  }
}

audio('{"op":"masterVolume","volume":0.25}');
expect({ op: "masterState" }, "volume", 0.25);
const id = JSON.parse(audio('{"op":"pcmBegin","frames":72000}')!).id;
expect({ op: "duration", sound: id }, "seconds", 1.5);
print(`PASS volume and duration under ${found}`);
