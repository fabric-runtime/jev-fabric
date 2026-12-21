// Both commands share one session budget, concurrently; neither restarts its clock.
// bun examples/native/scoped.ts
import { Fabric } from '../../clients/typescript/jev-fabric.ts'

const fabric = await Fabric.open()
try {
  const [first, second] = await Promise.all([
    fabric.exec(['/bin/echo', 'first']),
    fabric.exec(['/bin/echo', 'second']),
  ])
  console.log(JSON.stringify(first))
  console.log(JSON.stringify(second))
} finally {
  await fabric.close()
}
