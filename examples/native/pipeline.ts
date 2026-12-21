// A literal argv, one owned process group, one bounded receipt.
// bun examples/native/pipeline.ts
import { Fabric } from '../../clients/typescript/jev-fabric.ts'

const fabric = await Fabric.open()
try {
  const result = await fabric.exec(['/bin/sh', '-c', "cat <<'TEXT' | tr a-z A-Z\nhello jev-fabric\nTEXT"])
  console.log(JSON.stringify(result))
} finally {
  await fabric.close()
}
