// Opt-in: sends only synthetic text, one billed Jev call. Credentials resolve
// privately from the provider key or JEV_CREDENTIAL_COMMAND.
// bun examples/native/judge.ts
import { Fabric } from '../../clients/typescript/jev-fabric.ts'

const fabric = await Fabric.open({ maxEvaluations: 1, maxTokens: 10000 })
try {
  const answer = await fabric.jev({
    state: 'Synthetic build: 12 tests passed.',
    questions: { healthy: { type: 'noul', instructions: 'Do the observed tests appear healthy?' } },
  })
  console.log(JSON.stringify(answer))
} finally {
  await fabric.close()
}
