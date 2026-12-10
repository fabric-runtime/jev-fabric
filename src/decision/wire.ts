// The decision protocol (native/DecisionWire.bend): strict request
// validation, each API's request body, and a lossless typed reply. Pure:
// routing, credentials and capability policy belong to the caller.
//
// Errors are code 22 with the native messages (a parse error's code is its
// position), so the CLI exits and prints exactly as 0.8.1 did.

import * as Codec from '../codec/codec.ts'
import type {Json, Member} from '../codec/json.ts'
import {field, jarr, jnum, jobj, jstr, NULL} from '../codec/json.ts'
import type {Result} from '../codec/result.ts'
import {Failure, attempt, guard, unwrap as unwrapResult} from '../codec/result.ts'
import {cpLength, utf8Width, isScalar} from '../codec/text.ts'
import type {Decimal} from '../codec/wire.ts'
import * as Generated from './generated.ts'
import * as W from './w.ts'

export const BYTES_MAX = 16777216

// bool, noul and predicate are the boolean question.
export const kind = (value: string): string => (value === 'bool' || value === 'noul' || value === 'predicate' ? 'boolean' : value)

// No C0 controls, no DEL.
export function clean(s: string): boolean {
  for (let i = 0; i < s.length; i++) {
    const c = s.charCodeAt(i)
    if (c < 32 || c === 127) return false
  }
  return true
}

export const identifier = (s: string, limit: number): boolean => W.label(s, limit) && clean(s)

// Model maxLength counts Unicode scalars (JSON Schema), unlike protocol labels.
export function optionalModel(value: Json | undefined): void {
  if (value === undefined) return
  if (value.t !== 'str') throw new Failure(22, 'Decision model must be a string')
  const text = value.v
  guard(text !== '' && cpLength(text) <= 256 && clean(text), 'Invalid decision target model')
}

export function optionalString(value: Json | undefined, limit: number): void {
  if (value === undefined) return
  guard(identifier(W.string(value), limit), 'invalid decision label')
}

const PROFILE_FORBIDDEN = ['__proto__', 'prototype', 'constructor']

export function profileName(text: string): boolean {
  if (text === '' || cpLength(text) > 128) return false
  if (!/^[A-Za-z0-9_.-]*$/.test(text)) return false
  return !PROFILE_FORBIDDEN.includes(text)
}

function optionalProfile(value: Json | undefined): void {
  if (value === undefined) return
  if (value.t !== 'str') throw new Failure(22, 'Decision profile must be a string')
  guard(profileName(value.v), 'Invalid decision profile name')
}

export function optionalBool(value: Json | undefined): void {
  if (value === undefined || value.t === 'bool') return
  throw new Failure(22, 'expected boolean option')
}

export function optionalTemperature(value: Json | undefined): void {
  if (value !== undefined) W.decimal(value, 2n)
}

export function options(value: Json | undefined): void {
  if (value !== undefined) W.object(value)
}

// Strict RFC 4648 alphabet with canonical padding bits.
const b64 = (c: number) => (c >= 65 && c <= 90) || (c >= 97 && c <= 122) || (c >= 48 && c <= 57) || c === 43 || c === 47
const TAIL2 = 'AQgw'
const TAIL3 = 'AEIMQUYcgkosw048'

export function base64(s: string): boolean {
  const n = s.length
  let i = 0
  while (i < n) {
    const rest = n - i
    if (rest < 4) return false
    const a = s.charCodeAt(i)
    const b = s[i + 1]!
    const c = s[i + 2]!
    const d = s[i + 3]!
    if (rest === 4 && c === '=' && d === '=') return b64(a) && TAIL2.includes(b)
    if (rest === 4 && d === '=') return b64(a) && b64(b.charCodeAt(0)) && TAIL3.includes(c)
    if (!(b64(a) && b64(b.charCodeAt(0)) && b64(c.charCodeAt(0)) && b64(d.charCodeAt(0)))) return false
    i += 4
  }
  return true
}

const blank = (s: string) => /^[ \t\n\r]*$/.test(s)

// Codec.string_cost: the budget left after a string's UTF-8 bytes.
export function stringCost(s: string, budget: number): number | null {
  for (let i = 0; i < s.length; ) {
    const c = s.codePointAt(i)!
    i += c > 0xffff ? 2 : 1
    const w = utf8Width(c)
    if (!isScalar(c) || budget < w) return null
    budget -= w
  }
  return budget
}

function imageRef(value: Json | undefined): void {
  if (value === undefined) return
  if (value.t !== 'str') throw new Failure(22, 'image ref must be a string')
  guard(!blank(value.v), 'invalid image ref')
  if (stringCost(value.v, 1024) === null) throw new Failure(22, 'image ref exceeds 1024 bytes')
}

const IMAGE_MIMES = ['image/png', 'image/jpeg', 'image/webp', 'image/gif']
const GEMINI_IMAGE_MIMES = [...IMAGE_MIMES, 'image/heic', 'image/heif', 'image/bmp', 'image/tiff']
const AUDIO_MIMES = [
  'audio/wav',
  'audio/mp3',
  'audio/mpeg',
  'audio/aiff',
  'audio/aac',
  'audio/ogg',
  'audio/flac',
  'audio/m4a',
  'audio/l16',
  'audio/opus',
  'audio/alaw',
  'audio/mulaw',
  'audio/webm',
]
const VIDEO_MIMES = ['video/mp4', 'video/mpeg', 'video/mpg', 'video/mov', 'video/avi', 'video/x-flv', 'video/webm', 'video/wmv', 'video/3gpp']
const DOCUMENT_MIMES = [
  'application/pdf',
  'text/csv',
  'application/vnd.openxmlformats-officedocument.presentationml.presentation',
  'application/vnd.ms-powerpoint',
  'application/vnd.oasis.opendocument.presentation',
  'application/vnd.openxmlformats-officedocument.wordprocessingml.document',
  'application/msword',
  'application/vnd.openxmlformats-officedocument.wordprocessingml.template',
  'application/vnd.oasis.opendocument.text',
  'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet',
  'application/vnd.ms-excel',
  'application/vnd.oasis.opendocument.spreadsheet',
]
const IMAGE_DETAILS = ['low', 'high', 'auto', 'original']
const MEDIA_RESOLUTIONS = ['low', 'medium', 'high', 'ultra_high']

function optionalEnum(value: Json | undefined, allowed: readonly string[], message: string): void {
  if (value === undefined) return
  if (value.t !== 'str' || !allowed.includes(value.v)) throw new Failure(22, message)
}

function mediaUri(value: Json): string {
  const u = W.string(value)
  guard(u.startsWith('https://') && cpLength(u) <= 4096, 'invalid media URI')
  for (let i = 0; i < u.length; i++) {
    const c = u.charCodeAt(i)
    guard(c >= 33 && c <= 126 && c !== 92, 'invalid media URI')
  }
  const rest = u.slice(8)
  const stop = rest.search(/[/?#]/)
  const authority = stop < 0 ? rest : rest.slice(0, stop)
  guard(authority !== '' && !authority.includes('@') && /^[0-9A-Za-z.-]+(?::[0-9]+)?$/.test(authority), 'invalid media URI')
  return u
}

function positiveInt(value: Json, max: bigint, message: string): void {
  const n = W.scalar(value, 0, max)
  guard(n >= 1n, message)
}

function durationString(value: Json, message: string): void {
  const s = W.string(value)
  guard(/^[0-9]+(\.[0-9]+)?s$/.test(s), message)
}

function stringArrayEnum(value: Json, allowed: readonly string[], message: string): void {
  const items = W.array(value)
  guard(items.length >= 1 && items.length <= allowed.length, message)
  for (const item of items) {
    if (item.t !== 'str' || !allowed.includes(item.v)) throw new Failure(22, message)
  }
}

function audioProcessing(value: Json | undefined): void {
  if (value === undefined) return
  if (value.t === 'str') {
    guard(value.v === 'static', 'invalid audio processing mode')
    return
  }
  const fields = W.object(value)
  guard(W.only(fields, ['type', 'start_offset', 'end_offset']), 'unknown audio processing field')
  guard(W.string(W.need(value, 'type')) === 'static', 'invalid audio processing mode')
  const start = field(value, 'start_offset')
  const end = field(value, 'end_offset')
  if (start !== undefined) durationString(start, 'invalid audio offset')
  if (end !== undefined) durationString(end, 'invalid audio offset')
}

function videoProcessing(value: Json | undefined): void {
  if (value === undefined) return
  if (value.t === 'str') {
    guard(value.v === 'static' || value.v === 'agentic', 'invalid video processing mode')
    return
  }
  const fields = W.object(value)
  guard(W.only(fields, ['type', 'start_offset', 'end_offset', 'fps', 'content_layers']), 'unknown video processing field')
  guard(W.string(W.need(value, 'type')) === 'static', 'invalid video processing mode')
  const start = field(value, 'start_offset')
  const end = field(value, 'end_offset')
  const fps = field(value, 'fps')
  const layers = field(value, 'content_layers')
  if (start !== undefined) durationString(start, 'invalid video offset')
  if (end !== undefined) durationString(end, 'invalid video offset')
  if (fps !== undefined) {
    const d = W.decimal(fps, 1000n)
    guard(d.whole > 0n || /[1-9]/.test(d.fraction), 'invalid video fps')
  }
  if (layers !== undefined) stringArrayEnum(layers, ['frames', 'audio', 'transcript'], 'invalid video content_layers')
}

function pageOptions(value: Json): void {
  const fields = W.object(value)
  guard(W.only(fields, ['start_page', 'end_page', 'content_layers']), 'unknown document page_options field')
  const start = field(value, 'start_page')
  const end = field(value, 'end_page')
  const layers = field(value, 'content_layers')
  if (start !== undefined) positiveInt(start, 2147483647n, 'invalid document start_page')
  if (end !== undefined) positiveInt(end, 2147483647n, 'invalid document end_page')
  if (layers !== undefined) stringArrayEnum(layers, ['page_image', 'page_text'], 'invalid document content_layers')
}

function spreadsheetOptions(value: Json): void {
  const fields = W.object(value)
  guard(W.only(fields, ['visible_cells', 'sheet_index', 'content_layers']), 'unknown document spreadsheet_options field')
  const cells = field(value, 'visible_cells')
  const sheet = field(value, 'sheet_index')
  const layers = field(value, 'content_layers')
  if (cells !== undefined) guard(identifier(W.string(cells), 128), 'invalid document visible_cells')
  if (sheet !== undefined) positiveInt(sheet, 2147483647n, 'invalid document sheet_index')
  if (layers !== undefined) stringArrayEnum(layers, ['visual', 'data', 'formulas'], 'invalid spreadsheet content_layers')
}

function documentProcessing(value: Json | undefined): void {
  if (value === undefined) return
  if (value.t === 'str') {
    guard(value.v === 'static', 'invalid document processing mode')
    return
  }
  const fields = W.object(value)
  guard(W.only(fields, ['type', 'page_options', 'spreadsheet_options']), 'unknown document processing field')
  guard(W.string(W.need(value, 'type')) === 'static', 'invalid document processing mode')
  const pages = field(value, 'page_options')
  const sheets = field(value, 'spreadsheet_options')
  if (pages !== undefined) pageOptions(pages)
  if (sheets !== undefined) spreadsheetOptions(sheets)
}

function images(items: Json[]): void {
  for (const image of items) {
    const fields = W.object(image)
    guard(W.only(fields, ['type', 'data', 'mimeType', 'ref', 'detail', 'resolution']), 'unknown image field')
    const t = field(image, 'type')
    guard(t === undefined || (t.t === 'str' && t.v === 'image'), 'invalid image type')
    imageRef(field(image, 'ref'))
    optionalEnum(field(image, 'detail'), IMAGE_DETAILS, 'invalid image detail')
    optionalEnum(field(image, 'resolution'), MEDIA_RESOLUTIONS, 'invalid media resolution')
    const data = W.string(W.need(image, 'data'))
    guard(data !== '' && base64(data), 'invalid image base64')
    const mime = W.string(W.need(image, 'mimeType'))
    guard(IMAGE_MIMES.includes(mime), 'invalid image MIME type')
  }
}

function optionalImages(value: Json | undefined): void {
  if (value === undefined) return
  const items = W.array(value)
  guard(items.length <= 128, 'too many images')
  images(items)
}

function mediaItem(item: Json): void {
  const fields = W.object(item)
  const kindText = W.string(W.need(item, 'type'))
  const data = field(item, 'data')
  const uri = field(item, 'uri')
  guard((data !== undefined) !== (uri !== undefined), 'media item requires exactly one of data or uri')
  if (data !== undefined) {
    const raw = W.string(data)
    guard(raw !== '' && base64(raw), 'invalid media base64')
  }
  if (uri !== undefined) mediaUri(uri)
  const mime = W.string(W.need(item, 'mimeType'))
  switch (kindText) {
    case 'image':
      guard(W.only(fields, ['type', 'data', 'uri', 'mimeType', 'ref', 'detail', 'resolution']), 'unknown media field')
      guard(GEMINI_IMAGE_MIMES.includes(mime), 'invalid image MIME type')
      imageRef(field(item, 'ref'))
      optionalEnum(field(item, 'detail'), IMAGE_DETAILS, 'invalid image detail')
      optionalEnum(field(item, 'resolution'), MEDIA_RESOLUTIONS, 'invalid media resolution')
      return
    case 'audio': {
      guard(W.only(fields, ['type', 'data', 'uri', 'mimeType', 'channels', 'sampleRate', 'processing']), 'unknown media field')
      guard(AUDIO_MIMES.includes(mime), 'invalid audio MIME type')
      const channels = field(item, 'channels')
      const sampleRate = field(item, 'sampleRate')
      if (channels !== undefined) positiveInt(channels, 256n, 'invalid audio channels')
      if (sampleRate !== undefined) positiveInt(sampleRate, 1000000n, 'invalid audio sampleRate')
      audioProcessing(field(item, 'processing'))
      return
    }
    case 'video': {
      guard(W.only(fields, ['type', 'data', 'uri', 'mimeType', 'resolution', 'processing', 'name']), 'unknown media field')
      guard(VIDEO_MIMES.includes(mime), 'invalid video MIME type')
      optionalEnum(field(item, 'resolution'), MEDIA_RESOLUTIONS, 'invalid media resolution')
      videoProcessing(field(item, 'processing'))
      optionalString(field(item, 'name'), 256)
      return
    }
    case 'document':
      guard(W.only(fields, ['type', 'data', 'uri', 'mimeType', 'resolution', 'processing']), 'unknown media field')
      guard(DOCUMENT_MIMES.includes(mime), 'invalid document MIME type')
      optionalEnum(field(item, 'resolution'), MEDIA_RESOLUTIONS, 'invalid media resolution')
      documentProcessing(field(item, 'processing'))
      return
    default:
      throw new Failure(22, 'invalid media type')
  }
}

function optionalMedia(value: Json | undefined): void {
  if (value === undefined) return
  const items = W.array(value)
  guard(items.length <= 128, 'too many media items')
  for (const item of items) mediaItem(item)
}

function questionImages(value: Json | undefined): void {
  if (value === undefined) return
  const items = W.array(value)
  guard(items.length <= 128, 'too many question images')
  for (const image of items) {
    const fields = W.object(image)
    guard(W.only(fields, ['type', 'data', 'uri', 'mimeType', 'detail']), 'unknown question image field')
    const t = field(image, 'type')
    guard(t === undefined || (t.t === 'str' && t.v === 'image'), 'invalid image type')
    const data = field(image, 'data')
    const uri = field(image, 'uri')
    guard((data !== undefined) !== (uri !== undefined), 'question image requires exactly one of data or uri')
    if (data !== undefined) {
      const raw = W.string(data)
      guard(raw !== '' && base64(raw), 'invalid image base64')
      const mime = W.string(W.need(image, 'mimeType'))
      guard(IMAGE_MIMES.includes(mime), 'invalid image MIME type')
    } else if (uri !== undefined) {
      mediaUri(uri)
      const mime = field(image, 'mimeType')
      if (mime !== undefined) guard(IMAGE_MIMES.includes(W.string(mime)), 'invalid image MIME type')
    }
    optionalEnum(field(image, 'detail'), IMAGE_DETAILS, 'invalid image detail')
  }
}

// Box (one bounding box in an image) is a TypeSafe Jev 1.14 type.
// Score accepts 2..255 levels structurally; adapters with a 10-level cap enforce it in body().
function questionKind(k: string, q: Json): void {
  if (k === 'boolean') return W.noulCriteria(field(q, 'criteria'))
  if (k === 'box') {
    if (field(q, 'criteria') !== undefined) throw new Failure(22, 'Box questions take no criteria')
    return
  }
  if (k === 'score') {
    const items = W.array(W.need(q, 'criteria'))
    guard(items.length >= 2 && items.length <= 255 && items.every(W.description), 'invalid Score criteria')
    return
  }
  W.questionKind(k, q)
}

function question(q: Json): void {
  const fields = W.object(q)
  guard(W.only(fields, ['type', 'instructions', 'criteria', 'images']), 'unknown question field')
  guard(W.description(W.need(q, 'instructions')), 'invalid instructions')
  questionKind(kind(W.string(W.need(q, 'type'))), q)
  questionImages(field(q, 'images'))
}

export const REQUEST_FIELDS = ['state', 'questions', 'images', 'media', 'model', 'provider', 'profile', 'api', 'endpoint', 'allowLocal', 'allowGenerated', 'providerOptions', 'temperature']

function checkRequest(value: Json): Json {
  unwrapResult(Codec.validateWithLimit(value, BYTES_MAX))
  const fields = W.object(value)
  guard(W.only(fields, REQUEST_FIELDS), 'unknown decision request field')
  guard(W.description(W.need(value, 'state')), 'invalid decision state')
  const qfields = W.object(W.need(value, 'questions'))
  guard(qfields.length >= 1 && qfields.length <= 128, 'invalid question count')
  for (const [id, q] of qfields) {
    guard(identifier(id, 128), 'invalid question id')
    question(q)
  }
  optionalModel(field(value, 'model'))
  optionalString(field(value, 'provider'), 128)
  optionalProfile(field(value, 'profile'))
  optionalString(field(value, 'api'), 128)
  optionalString(field(value, 'endpoint'), 4096)
  optionalBool(field(value, 'allowLocal'))
  optionalBool(field(value, 'allowGenerated'))
  optionalTemperature(field(value, 'temperature'))
  options(field(value, 'providerOptions'))
  optionalImages(field(value, 'images'))
  optionalMedia(field(value, 'media'))
  return value
}

export const validateRequest = (value: Json): Result<Json> => attempt(() => checkRequest(value))

export const request = (text: string): Result<Json> =>
  attempt(() => checkRequest(unwrapResult(Codec.readWithLimit(text, BYTES_MAX))))

export const optionalMember = (key: string, value: Json | undefined): Member[] => (value === undefined ? [] : [[key, value]])

function noOption(value: Json | undefined): void {
  if (value !== undefined) throw new Failure(22, 'option unsupported by decision API')
}

// A description as text: a string as is, anything else as its JSON.
const text = (value: Json): string => (value.t === 'str' ? value.v : unwrapResult(Codec.encodeWithLimit(value, BYTES_MAX)))

function booleanWireKind(api: string): string {
  if (api === 'system-one' || api === 'llama-system-one' || api === 'cloudflare' || api === 'gemini-decisions') return 'noul'
  if (api === 'openai-decisions') return 'predicate'
  return 'boolean'
}

const wireKind = (k: string, api: string): string => (k === 'boolean' ? booleanWireKind(api) : k)

function noQuestionImages(fields: Member[], message = 'Per-question images are supported only by direct openai-decisions'): void {
  for (const [, q] of fields) {
    const imgs = field(q, 'images')
    guard(imgs === undefined || W.array(imgs).length === 0, message)
  }
}

function standardQuestions(fields: Member[], api: string): Member[] {
  noQuestionImages(fields)
  return fields.map(([id, q]) => {
    const k = kind(W.string(W.need(q, 'type')))
    if (k === 'score') guard(W.array(W.need(q, 'criteria')).length <= 10, 'invalid Score criteria')
    const instruction = W.need(q, 'instructions')
    const extras = optionalMember('criteria', field(q, 'criteria'))
    return [id, jobj([['type', jstr(wireKind(k, api))], ['instructions', instruction], ...extras])] as Member
  })
}

const choiceDescription = (value: Json): Member[] => (value.t === 'null' ? [] : [['description', jstr(text(value))]])

function openaiCriteria(k: string, q: Json): Member[] {
  if (k === 'choice') {
    const fields = W.object(W.need(q, 'criteria'))
    guard(fields.length >= 2 && fields.length <= 255, 'OpenAI choice requires 2..255 options')
    return [['choices', jarr(fields.map(([id, d]) => jobj([['value', jstr(id)], ...choiceDescription(d)])))]]
  }
  if (k === 'score') {
    const items = W.array(W.need(q, 'criteria'))
    guard(items.length >= 2 && items.length <= 10, 'invalid Score criteria')
    return [
      [
        'levels',
        jarr(
          items.map((item, i) =>
            jobj([
              ['label', jstr(String(i))],
              ['description', jstr(text(item))],
            ]),
          ),
        ),
      ],
    ]
  }
  return []
}

// Predicate has no criteria slot: the criteria go into its instructions.
function openaiInstruction(instruction: Json, k: string, criteria: Json | undefined): string {
  if (k === 'boolean' && criteria !== undefined)
    return text(
      jobj([
        ['instructions', instruction],
        ['criteria', criteria],
      ]),
    )
  return text(instruction)
}

function openaiImagePart(image: Json): Json {
  const data = field(image, 'data')
  const uri = field(image, 'uri')
  const detail = field(image, 'detail')
  let imageUrl: string
  if (data !== undefined) {
    const mime = W.string(W.need(image, 'mimeType'))
    guard(IMAGE_MIMES.includes(mime), 'unsupported OpenAI image MIME')
    imageUrl = `data:${mime};base64,${W.string(data)}`
  } else {
    imageUrl = W.string(W.need(image, 'uri'))
  }
  return jobj([['type', jstr('input_image')], ['image_url', jstr(imageUrl)], ...(detail === undefined ? [] : ([['detail', detail]] as Member[]))])
}

function imageParts(items: Json[]): Json[] {
  return items.map(openaiImagePart)
}

function openaiQuestions(fields: Member[], allowQuestionImages: boolean): Json[] {
  return fields.map(([id, q]) => {
    const k = kind(W.string(W.need(q, 'type')))
    const instruction = W.need(q, 'instructions')
    const instructionsText = openaiInstruction(instruction, k, field(q, 'criteria'))
    const qImgs = field(q, 'images')
    const qImgItems = qImgs === undefined ? [] : W.array(qImgs)
    guard(qImgItems.length === 0 || allowQuestionImages, 'Per-question images are supported only by direct openai-decisions')
    const instructionsValue: Json =
      qImgItems.length === 0
        ? jstr(instructionsText)
        : jarr([
            jobj([
              ['type', jstr('input_text')],
              ['text', jstr(instructionsText)],
            ]),
            ...imageParts(qImgItems),
          ])
    const extra = openaiCriteria(k, q)
    return jobj([['name', jstr(id)], ['type', jstr(wireKind(k, 'openai-decisions'))], ['instructions', instructionsValue], ...extra])
  })
}

function openaiMediaParts(media: Json | undefined): Json[] {
  if (media === undefined) return []
  const items = W.array(media)
  const out: Json[] = []
  for (const item of items) {
    guard(W.string(W.need(item, 'type')) === 'image', 'non-image media unsupported by decision API')
    out.push(openaiImagePart(item))
  }
  return out
}

function openaiInput(state: Json, imgs: Json | undefined, media: Json | undefined, useInputJson: boolean): Json {
  const mediaParts = openaiMediaParts(media)
  const imgParts = imgs === undefined ? [] : imageParts(W.array(imgs))
  const parts = [...imgParts, ...mediaParts]
  if (useInputJson) {
    const validJsonInput = state.t === 'obj' || (state.t === 'arr' && state.items.every((item) => item.t === 'obj'))
    guard(validJsonInput, 'OpenAI inputJson requires state to be an object or array of objects')
    unwrapResult(Codec.encodeWithLimit(state, 262144))
    const content = jarr([
      jobj([
        ['type', jstr('input_json')],
        ['data', state],
      ]),
      ...parts,
    ])
    return jarr([
      jobj([
        ['role', jstr('user')],
        ['content', content],
      ]),
    ])
  }
  const stateText = text(state)
  if (imgs === undefined && mediaParts.length === 0) return jstr(stateText)
  const content = jarr([
    jobj([
      ['type', jstr('input_text')],
      ['text', jstr(stateText)],
    ]),
    ...parts,
  ])
  return jarr([
    jobj([
      ['role', jstr('user')],
      ['content', content],
    ]),
  ])
}

function combinedInlineImages(req: Json, allowWideMimes = false): Json | undefined {
  const imgs = field(req, 'images')
  const media = field(req, 'media')
  const fromMedia: Json[] = []
  if (media !== undefined) {
    for (const item of W.array(media)) {
      guard(W.string(W.need(item, 'type')) === 'image', 'non-image media unsupported by decision API')
      guard(field(item, 'uri') === undefined, 'media URI unsupported by decision API')
      if (!allowWideMimes) guard(IMAGE_MIMES.includes(W.string(W.need(item, 'mimeType'))), 'invalid image MIME type')
      fromMedia.push(item)
    }
  }
  if (imgs === undefined && fromMedia.length === 0) return undefined
  const base = imgs === undefined ? [] : W.array(imgs)
  const all = [...base, ...fromMedia]
  guard(all.length <= 128, 'too many images')
  return jarr(all)
}

function noImages(value: Json | undefined): void {
  if (value === undefined || (value.t === 'arr' && value.items.length === 0)) return
  throw new Failure(22, 'images unsupported by decision API')
}

// Workers AI Clef: the flat model/state/questions/images body.
function cloudflareModel(model: string): string {
  if (model === '@cf/cloudflare/clef' || model === 'clef') return 'clef'
  if (model === '@cf/cloudflare/clef-flash' || model === 'clef-flash') return 'clef-flash'
  throw new Failure(22, 'unsupported Cloudflare decision model')
}

const cloudflareId = (s: string) => /^[A-Za-z0-9_.-]*$/.test(s)
const cloudflareInstruction = (v: Json) => (v.t === 'str' ? v.v !== '' : W.description(v))

function cloudflareQuestions(fields: Member[]): void {
  for (const [id, q] of fields) {
    guard(W.label(id, 100) && cloudflareId(id), 'invalid Cloudflare question id')
    guard(cloudflareInstruction(W.need(q, 'instructions')), 'invalid Cloudflare instructions')
    const k = W.string(W.need(q, 'type'))
    if (k === 'choice') guard(W.object(W.need(q, 'criteria')).length >= 2, 'Cloudflare choice requires two options')
  }
}

const padding = (data: string): number => (data.endsWith('==') ? 2 : data.endsWith('=') ? 1 : 0)

// Decoded bytes of canonical base64 (length in scalars, as Bend counts it).
export const decodedBytes = (data: string): number => Math.max(0, Math.floor(cpLength(data) / 4) * 3 - padding(data))

// Clef and SubQ Snap: at most 4 PNG, JPEG or WebP images, 4 MiB decoded
// each and 8 MiB in total; only the media-type key's name differs.
export function flatImageRows(items: Json[], remaining: number, typeKey: string, label: string): Json[] {
  const rows: Json[] = []
  for (const image of items) {
    const data = W.string(W.need(image, 'data'))
    const mime = W.string(W.need(image, 'mimeType'))
    guard(['image/png', 'image/jpeg', 'image/webp'].includes(mime), `unsupported ${label} image MIME`)
    const n = decodedBytes(data)
    guard(n <= 4194304 && n <= remaining, `${label} decoded image byte limit`)
    remaining -= n
    rows.push(
      jobj([
        [typeKey, jstr(mime)],
        ['base64', jstr(data)],
      ]),
    )
  }
  return rows
}

function flatImages(value: Json | undefined, typeKey: string, label: string): Member[] {
  if (value === undefined) return []
  const items = W.array(value)
  guard(items.length <= 4, `${label} image count limit`)
  return [['images', jarr(flatImageRows(items, 8388608, typeKey, label))]]
}

export const cloudflareImageRows = (items: Json[], remaining: number): Json[] => flatImageRows(items, remaining, 'content_type', 'Cloudflare')

function clefBody(state: Json, qs: Member[], req: Json, model: string): string {
  noOption(field(req, 'providerOptions'))
  const selector = cloudflareModel(model)
  guard(qs.length <= 64, 'Cloudflare question count limit')
  cloudflareQuestions(qs)
  const questions = standardQuestions(qs, 'cloudflare')
  const imgs = flatImages(combinedInlineImages(req), 'content_type', 'Cloudflare')
  return unwrapResult(Codec.encodeWithLimit(jobj([['model', jstr(selector)], ['state', state], ['questions', jobj(questions)], ...imgs]), 13631488))
}

function cloudflareWrapped(state: Json, qs: Member[], req: Json, model: string): string {
  noImages(combinedInlineImages(req))
  noOption(field(req, 'providerOptions'))
  const questions = standardQuestions(qs, 'cloudflare')
  const input = jobj([
    ['state', state],
    ['questions', jobj(questions)],
  ])
  return unwrapResult(
    Codec.encodeWithLimit(
      jobj([
        ['model', jstr(model)],
        ['input', input],
      ]),
      BYTES_MAX,
    ),
  )
}

const CLEF = ['clef', 'clef-flash', '@cf/cloudflare/clef', '@cf/cloudflare/clef-flash']

function cloudflareBody(state: Json, qs: Member[], req: Json, model: string): string {
  return CLEF.includes(model) ? clefBody(state, qs, req, model) : cloudflareWrapped(state, qs, req, model)
}

function llamaBody(state: Json, qs: Member[], req: Json, model: string): string {
  noOption(field(req, 'providerOptions'))
  const questions = standardQuestions(qs, 'llama-system-one')
  const v = combinedInlineImages(req)
  const imgs: Member[] =
    v === undefined
      ? []
      : [
          [
            'images',
            jarr(
              W.array(v).map((image) => {
                const data = W.string(W.need(image, 'data'))
                const mime = W.string(W.need(image, 'mimeType'))
                return jstr(`data:${mime};base64,${data}`)
              }),
            ),
          ],
        ]
  return unwrapResult(Codec.encodeWithLimit(jobj([['model', jstr(model)], ['state', state], ['questions', jobj(questions)], ...imgs]), BYTES_MAX))
}

const providerName = (value: Json | undefined): string => (value !== undefined && value.t === 'str' ? value.v : '')

function providerOptionKey(provider: string): string {
  if (provider === 'openrouter') return 'provider'
  if (provider === 'vercel' || provider === 'vercel-evaluate' || provider === 'vercel-decisions') return 'providerOptions'
  throw new Failure(22, 'providerOptions unsupported by decision provider')
}

const standardOptionKey = (provider: string, api: string): string => (api === 'vercel-evaluate' ? 'providerOptions' : providerOptionKey(provider))

export const typesafeRoute = (provider: string, api: string): boolean => provider === 'typesafe' && api === 'system-one'

// TypeSafe's one option is a header, not a body field: see headers.
function typesafeOptions(v: Json): Member[] {
  const fields = W.object(v)
  guard(W.only(fields, ['longContext']), 'unsupported TypeSafe option')
  optionalBool(field(v, 'longContext'))
  return []
}

function standardOptions(value: Json | undefined, provider: string, api: string): Member[] {
  if (value === undefined) return []
  if (typesafeRoute(provider, api)) return typesafeOptions(value)
  return [[standardOptionKey(provider, api), value]]
}

function openaiCacheOptions(value: Json | undefined): void {
  if (value === undefined || value.t === 'null') return
  const fields = W.object(value)
  guard(W.only(fields, ['mode', 'ttl']), 'unsupported OpenAI prompt_cache_options field')
  const mode = field(value, 'mode')
  if (mode !== undefined && mode.t !== 'null') optionalEnum(mode, ['implicit', 'explicit'], 'invalid OpenAI prompt_cache_options mode')
  const ttl = field(value, 'ttl')
  if (ttl !== undefined) optionalEnum(ttl, ['30m'], 'invalid OpenAI prompt_cache_options ttl')
}

function openaiDirectOptions(value: Json | undefined): {extras: Member[]; inputJson: boolean} {
  if (value === undefined) return {extras: [], inputJson: false}
  const fields = W.object(value)
  guard(W.only(fields, ['safety_identifier', 'prompt_cache_key', 'prompt_cache_options', 'inputJson']), 'unsupported OpenAI decision option')
  const s = field(value, 'safety_identifier')
  if (s !== undefined && s.t !== 'null') optionalString(s, 128)
  const k = field(value, 'prompt_cache_key')
  if (k !== undefined && k.t !== 'null') optionalString(k, 64)
  openaiCacheOptions(field(value, 'prompt_cache_options'))
  const ij = field(value, 'inputJson')
  optionalBool(ij)
  return {extras: fields.filter(([name]) => name !== 'inputJson'), inputJson: ij !== undefined && ij.t === 'bool' && ij.v}
}

function openaiOptions(value: Json | undefined, provider: string): {extras: Member[]; inputJson: boolean} {
  if (provider === 'vercel-decisions') return {extras: optionalMember('providerOptions', value), inputJson: false}
  return openaiDirectOptions(value)
}

// Gemini Decisions API (/v1beta/decisions): native calibrated noul/choice/score + multimodal input.
const geminiQuestionId = (id: string) => /^[A-Za-z0-9_-]{1,64}$/.test(id)
const geminiChoiceKey = (key: string) =>
  key !== '' && cpLength(key) <= 128 && stringCost(key, 512) !== null && clean(key) && !key.startsWith(' ') && !key.endsWith(' ') && !/[^\S ]/.test(key)

function geminiNoulCriteria(value: Json | undefined): Member[] {
  if (value === undefined) return []
  const fields = W.object(value)
  const mapped: Member[] = []
  for (const [k, v] of fields) {
    if (k === 'true') mapped.push(['true_description', jstr(text(v))])
    else if (k === 'false') mapped.push(['false_description', jstr(text(v))])
  }
  return mapped.length === 0 ? [] : [['criteria', jobj(mapped)]]
}

function geminiQuestions(qs: Member[]): Member[] {
  noQuestionImages(qs, 'Gemini question instructions are text-only')
  return qs.map(([id, q]) => {
    guard(geminiQuestionId(id), 'invalid Gemini question id')
    const k = kind(W.string(W.need(q, 'type')))
    const instrText = text(W.need(q, 'instructions'))
    guard(instrText !== '', 'invalid Gemini instructions')
    if (k === 'boolean') {
      return [id, jobj([['type', jstr('noul')], ['instructions', jstr(instrText)], ...geminiNoulCriteria(field(q, 'criteria'))])] as Member
    }
    if (k === 'choice') {
      const fields = W.object(W.need(q, 'criteria'))
      guard(fields.length >= 2 && fields.length <= 255, 'Gemini choice requires 2..255 options')
      const mapped: Member[] = fields.map(([opt, desc]) => {
        guard(geminiChoiceKey(opt), 'invalid Gemini choice key')
        return [opt, desc.t === 'null' ? jstr('') : jstr(text(desc))] as Member
      })
      return [id, jobj([['type', jstr('choice')], ['instructions', jstr(instrText)], ['criteria', jobj(mapped)]])] as Member
    }
    if (k === 'score') {
      const items = W.array(W.need(q, 'criteria'))
      guard(items.length >= 2 && items.length <= 255, 'Gemini score requires 2..255 levels')
      const mapped = items.map((item) => {
        const s = text(item)
        guard(s !== '', 'Gemini score level must not be empty')
        return jstr(s)
      })
      return [id, jobj([['type', jstr('score')], ['instructions', jstr(instrText)], ['criteria', jarr(mapped)]])] as Member
    }
    throw new Failure(22, 'unsupported Gemini question type')
  })
}

function geminiMediaBlock(item: Json): Json {
  const t = field(item, 'type')
  const kindText = t === undefined ? 'image' : W.string(t)
  const data = field(item, 'data')
  const uri = field(item, 'uri')
  const mime = W.need(item, 'mimeType')
  const base: Member[] = [
    ['type', jstr(kindText)],
    ...(data !== undefined ? ([['data', data]] as Member[]) : []),
    ...(uri !== undefined ? ([['uri', uri]] as Member[]) : []),
    ['mime_type', mime],
  ]
  if (kindText === 'image') return jobj([...base, ...optionalMember('resolution', field(item, 'resolution'))])
  if (kindText === 'audio') {
    return jobj([
      ...base,
      ...optionalMember('channels', field(item, 'channels')),
      ...optionalMember('sample_rate', field(item, 'sampleRate')),
      ...optionalMember('processing', field(item, 'processing')),
    ])
  }
  if (kindText === 'video') {
    return jobj([
      ...base,
      ...optionalMember('resolution', field(item, 'resolution')),
      ...optionalMember('processing', field(item, 'processing')),
      ...optionalMember('name', field(item, 'name')),
    ])
  }
  return jobj([...base, ...optionalMember('resolution', field(item, 'resolution')), ...optionalMember('processing', field(item, 'processing'))])
}

function geminiInput(state: Json, imgs: Json | undefined, media: Json | undefined): Json {
  const blocks: Json[] = []
  if (imgs !== undefined) for (const img of W.array(imgs)) blocks.push(geminiMediaBlock(img))
  if (media !== undefined) for (const item of W.array(media)) blocks.push(geminiMediaBlock(item))
  const stateText = text(state)
  if (blocks.length === 0) {
    guard(stateText !== '', 'Gemini input must not be empty')
    return jstr(stateText)
  }
  const textBlocks: Json[] =
    stateText === ''
      ? []
      : [
          jobj([
            ['type', jstr('text')],
            ['text', jstr(stateText)],
          ]),
        ]
  return jarr([...textBlocks, ...blocks])
}

function geminiBody(state: Json, qs: Member[], req: Json, model: string): string {
  noOption(field(req, 'providerOptions'))
  const input = geminiInput(state, field(req, 'images'), field(req, 'media'))
  const questions = geminiQuestions(qs)
  return unwrapResult(Codec.encodeWithLimit(jobj([['model', jstr(model)], ['input', input], ['questions', jobj(questions)]]), BYTES_MAX))
}

function typesafeFormat(mime: string): string {
  if (mime === 'image/png') return 'png'
  if (mime === 'image/jpeg') return 'jpg'
  throw new Failure(22, 'unsupported TypeSafe image MIME')
}

function typesafeRef(value: Json | undefined): string {
  if (value !== undefined && value.t === 'str') return value.v
  throw new Failure(22, 'TypeSafe images need a ref that appears in the state, instructions or criteria')
}

// Refs are unique and at most 65536 bytes together.
function typesafeAssetRows(items: Json[]): Member[] {
  const seen: string[] = []
  let budget = 65536
  return items.map((image) => {
    const ref = typesafeRef(field(image, 'ref'))
    guard(!seen.includes(ref), 'duplicate TypeSafe image ref')
    const left = stringCost(ref, budget)
    if (left === null) throw new Failure(22, 'TypeSafe image refs exceed 65536 bytes')
    const data = W.string(W.need(image, 'data'))
    const format = typesafeFormat(W.string(W.need(image, 'mimeType')))
    seen.push(ref)
    budget = left
    return [
      ref,
      jobj([
        ['type', jstr('image')],
        ['format', jstr(format)],
        ['data_base64', jstr(data)],
      ]),
    ] as Member
  })
}

const questionKinds = (fields: Member[]): string[] => fields.map(([, q]) => kind(providerName(field(q, 'type'))))
export const hasBox = (qs: Member[]): boolean => questionKinds(qs).includes('box')

function typesafeAssets(value: Json | undefined, qs: Member[]): Member[] {
  const items = value === undefined ? [] : W.array(value)
  guard(!hasBox(qs) || items.length > 0, 'Box questions need an image')
  const rows = typesafeAssetRows(items)
  return items.length === 0 ? [] : [['assets', jobj(rows)]]
}

function systemOneImages(value: Json | undefined, qs: Member[], provider: string): Member[] {
  if (provider === 'subq') return flatImages(value, 'mediaType', 'SubQ')
  if (provider === 'typesafe') return typesafeAssets(value, qs)
  noImages(value)
  return []
}

function nativeBodyFor(state: Json, qs: Member[], req: Json, api: string, model: string): string {
  if (api === 'cloudflare') return cloudflareBody(state, qs, req, model)
  if (api === 'llama-system-one') return llamaBody(state, qs, req, model)
  if (api === 'gemini-decisions') return geminiBody(state, qs, req, model)
  if (api === 'openai-decisions') {
    const provider = providerName(field(req, 'provider'))
    const {extras, inputJson} = openaiOptions(field(req, 'providerOptions'), provider)
    const input = openaiInput(state, field(req, 'images'), field(req, 'media'), inputJson)
    const questions = openaiQuestions(qs, provider !== 'vercel-decisions')
    return unwrapResult(Codec.encodeWithLimit(jobj([['model', jstr(model)], ['input', input], ['questions', jarr(questions)], ...extras]), BYTES_MAX))
  }
  guard(['system-one', 'vercel-evaluate'].includes(api), 'unsupported decision API')
  const provider = api === 'system-one' ? providerName(field(req, 'provider')) : ''
  const subq = provider === 'subq'
  const imgs = systemOneImages(combinedInlineImages(req), qs, provider)
  const questions = standardQuestions(qs, api)
  const extras: Member[] = [['model', jstr(model)], ...standardOptions(field(req, 'providerOptions'), providerName(field(req, 'provider')), api)]
  return unwrapResult(Codec.encodeWithLimit(jobj([['state', state], ['questions', jobj(questions)], ...extras, ...imgs]), subq ? 13631488 : BYTES_MAX))
}

function nativeBody(req: Json, api: string, model: string): string {
  noOption(field(req, 'temperature'))
  const state = W.need(req, 'state')
  const qfields = W.object(W.need(req, 'questions'))
  return nativeBodyFor(state, qfields, req, api, model)
}

function generatedOptions(value: Json | undefined, temperature: Json | undefined, api: string): Json {
  const fields = value === undefined ? [] : W.object(value)
  if (temperature === undefined) return jobj(fields)
  guard(api === 'google', 'temperature unsupported by decision API')
  guard(!W.named(fields, 'temperature'), 'duplicate temperature option')
  return jobj([['temperature', temperature], ...fields])
}

function stripGeneratedImage(image: Json): Json {
  return jobj([
    ...optionalMember('type', field(image, 'type')),
    ['data', W.need(image, 'data')],
    ['mimeType', W.need(image, 'mimeType')],
  ])
}

function generatedBody(req: Json, api: string, model: string): string {
  const state = W.need(req, 'state')
  const qs = W.need(req, 'questions')
  noQuestionImages(W.object(qs))
  const opts = generatedOptions(field(req, 'providerOptions'), field(req, 'temperature'), api)
  const combined = combinedInlineImages(req, api === 'google')
  const imgs: Member[] = combined === undefined ? [] : [['images', jarr(W.array(combined).map(stripGeneratedImage))]]
  const projected = jobj([['state', state], ['questions', qs], ['model', jstr(model)], ['providerOptions', opts], ...imgs])
  return unwrapResult(Generated.body(projected, api, model))
}

function bodyFor(req: Json, api: string, model: string): string {
  if (api === 'anthropic' || api === 'google') return generatedBody(req, api, model)
  return nativeBody(req, api, model)
}

function boxRoute(req: Json, api: string): void {
  const qfields = W.object(W.need(req, 'questions'))
  guard(!hasBox(qfields) || typesafeRoute(providerName(field(req, 'provider')), api), 'Box questions are supported only by TypeSafe')
}

// DecisionWire.body: the API's request body for the resolved model.
export const body = (value: Json, api: string, model: string): Result<string> =>
  attempt(() => {
    const checked = checkRequest(value)
    optionalModel(jstr(model))
    boxRoute(checked, api)
    return bodyFor(checked, api, model)
  })

const flag = (options: Json | undefined, key: string): boolean => {
  if (options === undefined) return false
  const v = field(options, key)
  return v !== undefined && v.t === 'bool' && v.v
}

const nonempty = (value: Json | undefined): boolean => value !== undefined && value.t === 'arr' && value.items.length > 0

export const TYPESAFE_IMAGES = 'TypeSafe-Danger-Zone-Images: true'
export const TYPESAFE_LONG_CONTEXT = 'TypeSafe-Danger-Zone-Long-Context: true'

// TypeSafe answers images, Box questions and long context only behind these
// opt-in headers; sending images or asking for long context is the opt-in.
export function headers(req: Json, provider: string, api: string): string[] {
  if (!typesafeRoute(provider, api)) return []
  return [
    ...(nonempty(field(req, 'images')) || nonempty(field(req, 'media')) ? [TYPESAFE_IMAGES] : []),
    ...(flag(field(req, 'providerOptions'), 'longContext') ? [TYPESAFE_LONG_CONTEXT] : []),
  ]
}

// ---- Usage -------------------------------------------------------------------------

export type Counts = [bigint, bigint] | null

// Missing usage is distinct from zero; malformed partial usage fails.
const count = (value: Json | undefined): bigint | null => (value === undefined || value.t === 'null' ? null : W.scalar(value, 0, W.NAT_MAX))

function usageCounts(u: Json, inputKey: string, outputKey: string): Counts {
  W.object(u)
  const i = count(field(u, inputKey))
  const o = count(field(u, outputKey))
  return i !== null && o !== null ? [i, o] : null
}

function maybeUsageOf(value: Json | undefined, i: string, o: string): Counts {
  if (value === undefined || value.t === 'null') return null
  return usageCounts(value, i, o)
}

export const maybeUsage = (value: Json | undefined, i: string, o: string): Result<Counts> => attempt(() => maybeUsageOf(value, i, o))

export const reportedUsage = (value: Json): Result<Counts> =>
  attempt(() => {
    const checked = unwrapResult(Codec.validateWithLimit(value, BYTES_MAX))
    W.object(checked)
    return maybeUsageOf(field(checked, 'usage'), 'input_tokens', 'output_tokens')
  })

function cloudflareNested(value: Json, state: Json | undefined): Json {
  if (state === undefined) return value
  if (state.t === 'str') {
    guard(state.v === 'Completed', 'Cloudflare decision not completed')
    return W.need(value, 'result')
  }
  throw new Failure(22, 'Cloudflare decision not completed')
}

function cloudflareResult(value: Json): Json {
  const result = W.need(value, 'result')
  return cloudflareNested(result, field(result, 'state'))
}

function countAdd(a: bigint, b: bigint): bigint {
  guard(a <= (W.NAT_MAX > b ? W.NAT_MAX - b : 0n), 'usage overflow')
  return a + b
}

function geminiUsageOf(u: Json | undefined): {counts: Counts; inputJson: Json; outputJson: Json} {
  if (u === undefined || u.t === 'null') return {counts: null, inputJson: NULL, outputJson: NULL}
  W.object(u)
  const rawInput = field(u, 'total_input_tokens')
  const rawOutput = field(u, 'total_output_tokens')
  const i = count(rawInput)
  const oRaw = count(rawOutput)
  const thought = count(field(u, 'total_thought_tokens'))
  const tool = count(field(u, 'total_tool_use_tokens'))
  const total = count(field(u, 'total_tokens'))
  guard(tool === null || tool === 0n, 'indeterminate Gemini tool usage')
  // Gemini Decision models produce 0 output tokens; proto3 JSON may omit zero-valued fields.
  const inferredZero = i !== null && oRaw === null && (thought === null || thought === 0n) && (total === null || total === i)
  const baseOut = inferredZero ? 0n : oRaw
  const o = baseOut === null ? null : thought === null ? baseOut : countAdd(baseOut, thought)
  if (total !== null) {
    if (i === null || o === null) throw new Failure(22, 'indeterminate Gemini usage total')
    guard(countAdd(i, o) === total, 'conflicting Gemini usage total')
  }
  const outputJson =
    thought !== null && o !== null
      ? jnum(o.toString())
      : inferredZero
        ? jnum('0')
        : nullDefault(rawOutput)
  return {counts: i !== null && o !== null ? [i, o] : null, inputJson: nullDefault(rawInput), outputJson}
}

function rawCounts(value: Json, api: string): Counts {
  switch (api) {
    case 'cloudflare':
      return maybeUsageOf(field(cloudflareResult(value), 'usage'), 'input_tokens', 'output_tokens')
    case 'vercel-evaluate':
      return maybeUsageOf(field(value, 'usage'), 'inputTokens', 'outputTokens')
    case 'gemini-decisions':
      return geminiUsageOf(field(value, 'usage')).counts
    case 'google':
    case 'anthropic':
      return usageCounts(unwrapResult(Generated.rawUsage(value, api)), 'input_tokens', 'output_tokens')
    case 'system-one':
    case 'llama-system-one':
    case 'openai-decisions':
      return maybeUsageOf(field(value, 'usage'), 'input_tokens', 'output_tokens')
    default:
      throw new Failure(22, 'unsupported decision API')
  }
}

// The provider's reported token counts, read apart from its answers.
export const rawUsage = (text: string, api: string): Result<Counts> =>
  attempt(() => {
    const value = unwrapResult(Codec.readWithLimit(text, BYTES_MAX))
    W.object(value)
    return rawCounts(value, api)
  })

const nullDefault = (value: Json | undefined): Json => value ?? NULL

const NULL_USAGE = (): Json =>
  jobj([
    ['input_tokens', NULL],
    ['output_tokens', NULL],
  ])

function normalizedUsage(value: Json | undefined, i: string, o: string): Json {
  if (value === undefined || value.t === 'null') return NULL_USAGE()
  usageCounts(value, i, o)
  return jobj([
    ['input_tokens', nullDefault(field(value, i))],
    ['output_tokens', nullDefault(field(value, o))],
  ])
}

function responseUsage(value: Json, api: string): Json {
  if (api === 'vercel-evaluate') return normalizedUsage(field(value, 'usage'), 'inputTokens', 'outputTokens')
  if (api === 'gemini-decisions') {
    const u = geminiUsageOf(field(value, 'usage'))
    return jobj([
      ['input_tokens', u.inputJson],
      ['output_tokens', u.outputJson],
    ])
  }
  return normalizedUsage(field(value, 'usage'), 'input_tokens', 'output_tokens')
}

// ---- Replies -----------------------------------------------------------------------

function unwrap(value: Json, api: string): Json {
  switch (api) {
    case 'cloudflare': {
      const s = W.need(value, 'success')
      if (!(s.t === 'bool' && s.v)) throw new Failure(22, 'Cloudflare decision failed')
      return cloudflareResult(value)
    }
    case 'anthropic':
    case 'google':
      return unwrapResult(Generated.unwrap(value, api))
    case 'system-one':
    case 'llama-system-one':
    case 'openai-decisions':
    case 'gemini-decisions':
    case 'vercel-evaluate':
      return value
    default:
      throw new Failure(22, 'unsupported decision API')
  }
}

function answerMap(items: Json[]): Member[] {
  const seen: string[] = []
  return items.map((a) => {
    const name = W.string(W.need(a, 'name'))
    guard(!seen.includes(name), 'duplicate answer name')
    seen.push(name)
    return [name, a] as Member
  })
}

const responseAnswers = (value: Json, api: string): Json => (api === 'openai-decisions' ? jobj(answerMap(W.array(value))) : jobj(W.object(value)))

function confidence(value: Json | undefined): Member[] {
  if (value === undefined) return []
  W.probability(value)
  return [['confidence', value]]
}

// Each row's value, never its position or label; probability lexemes kept.
const distributionKey = (value: Json, k: string): string => (k === 'score' ? W.scalar(value, 0, 9n).toString() : W.string(value))

function distributionRows(items: Json[], k: string): Member[] {
  const seen: string[] = []
  return items.map((row) => {
    const key = distributionKey(W.need(row, 'value'), k)
    guard(!seen.includes(key), 'duplicate probability value')
    const p = W.need(row, 'probability')
    seen.push(key)
    return [key, p] as Member
  })
}

const distributionObject = (value: Json, k: string, api: string): Json =>
  api === 'openai-decisions' ? jobj(distributionRows(W.array(value), k)) : jobj(W.object(value))

function probabilities(value: Json | undefined, expected: Member[], k: string, api: string): Member[] {
  if (value === undefined) return []
  const p = distributionObject(value, k, api)
  const fields = W.object(p)
  guard(fields.length === expected.length, 'probability key count mismatch')
  const sum = W.probabilitySum(expected, p)
  guard(W.withinTolerance(sum), 'probability mass outside tolerance')
  return [['probabilities', jobj(W.ordered(expected, p))]]
}

const common = (answer: Json, expected: Member[], k: string, api: string): Member[] => [
  ...confidence(field(answer, 'confidence')),
  ...probabilities(field(answer, 'probabilities'), expected, k, api),
]

const before = (a: Decimal, b: Decimal) => !W.decimalLe(b, a)

// Edges are fractions of the image from its top-left corner; lexemes kept.
function boxEdges(value: Json): Json {
  const fields = W.object(value)
  guard(W.only(fields, ['top', 'bottom', 'left', 'right']), 'unknown box edge')
  const top = W.need(value, 'top')
  const bottom = W.need(value, 'bottom')
  const left = W.need(value, 'left')
  const right = W.need(value, 'right')
  const [t, b, l, r] = [W.probability(top), W.probability(bottom), W.probability(left), W.probability(right)]
  guard(before(t, b) && before(l, r), 'empty or inverted box')
  return jobj([
    ['top', top],
    ['bottom', bottom],
    ['left', left],
    ['right', right],
  ])
}

function answerKind(k: string, q: Json, a: Json, actual: string, api: string): Json {
  switch (k) {
    case 'boolean': {
      const p = actual === 'noul' ? W.need(a, 'noul') : W.need(a, 'probability')
      W.probability(p)
      return jobj([['type', jstr('boolean')], ['probability', p], ...confidence(field(a, 'confidence'))])
    }
    case 'choice': {
      const expected = W.object(W.need(q, 'criteria'))
      const selected = W.need(a, 'choice')
      guard(W.named(expected, W.string(selected)), 'unknown selected choice')
      return jobj([['type', jstr('choice')], ['choice', selected], ...common(a, expected, 'choice', api)])
    }
    case 'score': {
      const levels = W.array(W.need(q, 'criteria'))
      const expected = W.indexed(levels)
      const score = W.need(a, 'score')
      W.decimal(score, BigInt(Math.max(0, levels.length - 1)))
      return jobj([['type', jstr('score')], ['score', score], ['legend', jobj(expected)], ...common(a, expected, 'score', api)])
    }
    case 'box': {
      const edges = boxEdges(W.need(a, 'box'))
      const c = field(a, 'confidence')
      return jobj([['type', jstr('box')], ['box', edges], ...(c === undefined || c.t === 'null' ? [] : confidence(c))])
    }
    default:
      throw new Failure(22, 'unknown answer type')
  }
}

function answer(q: Json, a: Json, api: string): Json {
  W.object(a)
  const actual = W.string(W.need(a, 'type'))
  if (actual === 'refusal') return a
  const k = kind(W.string(W.need(q, 'type')))
  guard(k === kind(actual), 'answer type mismatch')
  return answerKind(k, q, a, actual, api)
}

function responseModel(value: Json | undefined, fallback: string): Json {
  if (value === undefined) {
    optionalModel(jstr(fallback))
    return jstr(fallback)
  }
  optionalModel(value)
  return value
}

export const provenance = (api: string): string => (api === 'anthropic' || api === 'google' ? 'generated' : 'native')

function withRefusal(actual: Json, qs: Member[], refusal: Json | undefined, api: string): Json {
  if (refusal === undefined) return responseAnswers(actual, api)
  guard(api === 'anthropic' || api === 'google', 'unexpected global refusal')
  W.string(refusal)
  guard(W.object(actual).length === 0, 'ambiguous global refusal')
  return jobj(
    qs.map(([id]) => [
      id,
      jobj([
        ['type', jstr('refusal')],
        ['reason', refusal],
      ]),
    ]),
  )
}

function geminiFeedbackRefusal(value: Json, qs: Member[]): Json | undefined {
  const feedback = field(value, 'prompt_feedback')
  if (feedback === undefined || feedback.t === 'null') return undefined
  W.object(feedback)
  const reason = field(feedback, 'block_reason')
  if (reason === undefined || reason.t === 'null') return undefined
  guard(W.string(reason) !== '', 'empty Gemini block reason')
  const msg = field(feedback, 'block_reason_message')
  const extra: Member[] = msg === undefined || msg.t === 'null' ? [] : [['message', jstr(W.string(msg))]]
  const actual = field(value, 'answers')
  guard(actual === undefined || W.object(actual).length === 0, 'ambiguous global refusal')
  return jobj(
    qs.map(([id]) => [
      id,
      jobj([['type', jstr('refusal')], ['reason', reason], ...extra]),
    ]),
  )
}

// DecisionWire.reply: the provider's text as a normalized, lossless reply.
export const reply = (text: string, req: Json, provider: string, api: string, model: string): Result<Json> =>
  attempt(() => {
    const checked = checkRequest(req)
    guard(identifier(provider, 128), 'invalid resolved provider')
    const raw = unwrapResult(Codec.readWithLimit(text, BYTES_MAX))
    const value = unwrap(raw, api)
    const usage = responseUsage(value, api)
    const returnedModel = responseModel(field(value, 'model'), model)
    const qfields = W.object(W.need(checked, 'questions'))
    const actual =
      (api === 'gemini-decisions' ? geminiFeedbackRefusal(value, qfields) : undefined) ??
      withRefusal(W.need(value, 'answers'), qfields, field(value, 'refusal'), api)
    const afields = W.object(actual)
    guard(qfields.length === afields.length, 'answer key count mismatch')
    const safe: Member[] = qfields.map(([id, q]) => [id, answer(q, W.need(actual, id), api)])
    const result = jobj([
      ['provider', jstr(provider)],
      ['api', jstr(api)],
      ['model', returnedModel],
      ['answers', jobj(safe)],
      ['usage', usage],
      ['provenance', jobj([['kind', jstr(provenance(api))]])],
      ['raw', raw],
      ['rawJson', jstr(text)],
    ])
    // The complete serialized envelope must fit too.
    unwrapResult(Codec.encodeWithLimit(result, BYTES_MAX))
    return result
  })
