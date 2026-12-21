// One persistent session child keeps state across three JSONL requests.
// bun examples/native/persistent.ts
import { Fabric } from '../../clients/typescript/jev-fabric.ts'

const fabric = await Fabric.open()
try {
  const child = await fabric.spawn([
    '/bin/sh',
    '-c',
    `i=0; while IFS= read -r value; do i=$((i+1)); printf '{"count":%s,"value":%s}\\n' "$i" "$value"; done`,
  ])
  for (const value of ['10', '20', '30']) await fabric.write(child.id, `${value}\n`)
  await fabric.closeInput(child.id)
  console.log(JSON.stringify(await fabric.wait(child.id)))
} finally {
  await fabric.close()
}
