import { Prisma } from '@prisma/client'
import { vi } from 'vitest'
import type { SubscriptionLookups } from '@/server/paywall'

// An in-memory stand-in for the Prisma client, shared by the tests of the feed
// router. It honours only the query shapes the router uses and throws on any
// other, so a filter the code relies on is never silently ignored.

export const PUBKEY = '3bf0c63fcb93463407af97a5e5ee64fa883d107ef9e558472c4eb9aaaefa459d'
export const NPUB = 'npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w6'
export const URL_A = 'https://a.example/feed.xml'
export const URL_B = 'https://b.example/feed.xml'

export function ctx(db: unknown) {
  return { db: db as never, nostrPubkey: PUBKEY, clientIp: '127.0.0.1', subscriptionLookups: new Map() as SubscriptionLookups }
}

export type Feed = {
  id: string
  type: 'RSS' | 'NOSTR' | 'NOSTR_VIDEO'
  url: string | null
  npub: string | null
  title: string
  isActive: boolean
  lastFetchedAt: Date | null
}
export type Row = {
  id: string
  userPubkey: string
  feedId: string
  tags: string[]
  categoryId: string | null
  deletedAt: Date | null
  readListAppliedAt: Date | null
  organizedAt: Date | null
  updatedAt: Date
}
export type Category = {
  id: string
  userPubkey: string
  name: string
  color: string | null
  icon: string | null
  sortOrder: number
  styledAt: Date | null
  updatedAt: Date
}
export type Where = Record<string, unknown>

function checkDate(d: unknown) {
  if (d instanceof Date && Number.isNaN(d.getTime())) throw new Error('PrismaClientValidationError: Invalid Date')
}

function matchDate(value: Date | null, filter: unknown): boolean {
  if (filter === null) return value === null
  const f = filter as Record<string, unknown>
  for (const key of Object.keys(f)) {
    if (!['lt', 'gte', 'not'].includes(key)) throw new Error(`fake db: unsupported deletedAt filter ${key}`)
    checkDate(f[key])
  }
  if ('not' in f) {
    if (f.not !== null) throw new Error('fake db: only deletedAt.not = null is supported')
    if (value === null) return false
  }
  if (f.lt !== undefined && !(value !== null && value < (f.lt as Date))) return false
  if (f.gte !== undefined && !(value !== null && value >= (f.gte as Date))) return false
  return true
}

function categoryMatches(category: Category, where: Where): boolean {
  for (const [key, value] of Object.entries(where)) {
    switch (key) {
      case 'styledAt':
        if (!matchDate(category.styledAt, value)) return false
        break
      case 'OR':
        if (!(value as Where[]).some((w) => categoryMatches(category, w))) return false
        break
      default:
        throw new Error(`fake db: unsupported subscription category where key ${key}`)
    }
  }
  return true
}

// Throws on a where key it does not model, so a filter the code relies on can
// never be silently ignored by the fake.
function matches(row: Row, where: Where, categories: Category[] = []): boolean {
  for (const [key, value] of Object.entries(where)) {
    switch (key) {
      case 'id':
      case 'userPubkey':
      case 'categoryId':
        if (row[key] !== value) return false
        break
      case 'feedId':
        if (typeof value === 'string' ? row.feedId !== value : !(value as { in: string[] }).in.includes(row.feedId)) return false
        break
      case 'deletedAt':
      case 'organizedAt':
      case 'readListAppliedAt':
        if (!matchDate(row[key], value)) return false
        break
      case 'OR':
        if (!(value as Where[]).some((w) => matches(row, w, categories))) return false
        break
      case 'category': {
        const filter = value as Where
        if (Object.keys(filter).join() !== 'is') throw new Error('fake db: only category.is is supported')
        if (row.categoryId === null) return false
        // Fixtures name categories they do not create; the foreign key would
        // make them exist, so one not created counts as never styled.
        const category = categories.find((c) => c.id === row.categoryId) ?? ({ styledAt: null } as Category)
        if (!categoryMatches(category, filter.is as Where)) return false
        break
      }
      default:
        throw new Error(`fake db: unsupported subscription where key ${key}`)
    }
  }
  return true
}

type FeedWhere = { type?: string; url?: string; npub?: string; title?: { endsWith?: string; not?: { endsWith?: string } } }
function feedMatches(f: Feed, w: FeedWhere) {
  for (const key of Object.keys(w)) {
    if (!['type', 'url', 'npub', 'title'].includes(key)) throw new Error(`fake db: unsupported feed where key ${key}`)
  }
  if (w.type !== undefined && f.type !== w.type) return false
  if (w.url !== undefined && f.url !== w.url) return false
  if (w.npub !== undefined && f.npub !== w.npub) return false
  if (w.title?.endsWith && !f.title.endsWith(w.title.endsWith)) return false
  if (w.title?.not?.endsWith && f.title.endsWith(w.title.not.endsWith)) return false
  return true
}

type Prefs = Record<string, unknown>

// Matches the user's preference row as the subscription list claim and the
// watermark filter it, comparing strings by value and Dates and BigInts by order.
function prefsMatch(prefs: Prefs, where: Where): boolean {
  for (const [key, value] of Object.entries(where)) {
    switch (key) {
      case 'updatedAt': {
        // Postgres compares the instant, where Dates in JavaScript differ by identity
        if (!(value instanceof Date)) throw new Error('fake db: only updatedAt equality is supported')
        checkDate(value)
        if ((prefs.updatedAt as Date | undefined)?.getTime() !== value.getTime()) return false
        break
      }
      case 'OR':
        if (!(value as Where[]).some((w) => prefsMatch(prefs, w))) return false
        break
      case 'AND':
        if (!(value as Where[]).every((w) => prefsMatch(prefs, w))) return false
        break
      case 'userPubkey':
      case 'subscriptionListClaimToken':
      case 'subscriptionListClaimUntil':
      case 'lastSubscriptionSyncCreatedAt': {
        const field = prefs[key] ?? null
        if (value === null || typeof value !== 'object') {
          if (field !== value) return false
          break
        }
        const filter = value as Record<string, unknown>
        if (Object.keys(filter).join() !== 'lt') throw new Error(`fake db: only ${key}.lt is supported`)
        checkDate(filter.lt)
        if (!(field !== null && (field as number) < (filter.lt as number))) return false
        break
      }
      default:
        throw new Error(`fake db: unsupported preference where key ${key}`)
    }
  }
  return true
}

export const tick = () => new Promise((resolve) => setTimeout(resolve, 0))

// In-memory tables honouring the query shapes these paths use.
export function fakeDb(feeds: Feed[], rows: Row[], categories: Category[] = []) {
  let seq = 1000
  // The user's one preference row, which Prisma stamps with updatedAt on each
  // write that does not set it
  const preferences: { prefs: Prefs | null } = { prefs: null }
  const feedOf = (row: Row) => ({ ...feeds.find((f) => f.id === row.feedId)!, _count: { items: 0 }, items: [] })
  const withRelations = (row: Row) => ({ ...row, feed: feedOf(row), category: null })
  const byKey = (key: { userPubkey: string; feedId: string }) =>
    rows.find((r) => r.userPubkey === key.userPubkey && r.feedId === key.feedId)
  const newRow = (data: Partial<Row>) =>
    ({ id: `sub-${++seq}`, tags: [], categoryId: null, deletedAt: null, readListAppliedAt: null, organizedAt: null, ...data, updatedAt: new Date() }) as Row
  // Prisma's @updatedAt
  const touch = <T extends { updatedAt: Date }>(target: T, data: object) => Object.assign(target, data, { updatedAt: new Date() })
  return {
    feed: {
      findFirst: vi.fn(async ({ where }: { where: FeedWhere }) => feeds.find((f) => feedMatches(f, where)) ?? null),
      create: vi.fn(async ({ data }: { data: Partial<Feed> }) => {
        if (feeds.some((f) => f.type === data.type && ((data.url && f.url === data.url) || (data.npub && f.npub === data.npub))))
          throw new Error('P2002 Unique constraint failed on Feed')
        const feed = { id: `feed-${++seq}`, url: null, npub: null, isActive: false, lastFetchedAt: null, title: 'x', ...data } as Feed
        feeds.push(feed)
        return feed
      }),
      update: vi.fn(async ({ where, data }: { where: { id: string }; data: Partial<Feed> }) =>
        Object.assign(feeds.find((f) => f.id === where.id)!, data),
      ),
    },
    category: {
      findFirst: vi.fn(async ({ where }: { where: { userPubkey: string; name: string } }) =>
        categories.find((c) => c.userPubkey === where.userPubkey && c.name === where.name) ?? null,
      ),
      aggregate: vi.fn(async () => ({ _max: { sortOrder: categories.length ? Math.max(...categories.map((c) => c.sortOrder)) : null } })),
      create: vi.fn(async ({ data }: { data: Partial<Category> }) => {
        if (categories.some((c) => c.userPubkey === data.userPubkey && c.name === data.name))
          throw new Error('P2002 Unique constraint failed on Category')
        if (data.sortOrder !== undefined && data.sortOrder > 2147483647) throw new Error('integer out of range')
        if ([data.name, data.color, data.icon].some((v) => v?.includes('\u0000'))) throw new Error('invalid byte sequence 0x00')
        const category = { id: `cat-${++seq}`, color: null, icon: null, sortOrder: 0, styledAt: null, ...data, updatedAt: new Date() } as Category
        categories.push(category)
        return category
      }),
      updateMany: vi.fn(async ({ where, data }: {
        where: { userPubkey: string; id: { in: string[] }; OR?: Array<{ styledAt: unknown }> }
        data: Partial<Category>
      }) => {
        for (const key of Object.keys(where)) {
          if (!['userPubkey', 'id', 'OR'].includes(key)) throw new Error(`fake db: unsupported category where key ${key}`)
        }
        for (const w of where.OR ?? []) {
          if (Object.keys(w).join() !== 'styledAt') throw new Error('fake db: unsupported category OR filter')
        }
        const hit = categories.filter((c) => c.userPubkey === where.userPubkey && where.id.in.includes(c.id)
          && (where.OR === undefined || where.OR.some((w) => matchDate(c.styledAt, w.styledAt))))
        for (const c of hit) touch(c, data)
        return { count: hit.length }
      }),
      update: vi.fn(async ({ where, data }: { where: { id: string; userPubkey: string }; data: Partial<Category> }) => {
        const category = categories.find((c) => c.id === where.id && c.userPubkey === where.userPubkey)
        if (!category) throw new Error('P2025 Record not found')
        return touch(category, data)
      }),
      delete: vi.fn(async ({ where }: { where: { id: string; userPubkey: string } }) => {
        const i = categories.findIndex((c) => c.id === where.id && c.userPubkey === where.userPubkey)
        if (i < 0) throw new Error('P2025 Record not found')
        // onDelete: SetNull, which bypasses @updatedAt
        for (const r of rows) if (r.categoryId === where.id) r.categoryId = null
        return categories.splice(i, 1)[0]
      }),
      findMany: vi.fn(async ({ where, include }: {
        where: { userPubkey: string }
        include?: { _count?: { select: { subscriptions: true | { where: Where } } }; subscriptions?: { where?: Where } }
      }) => {
        const subsOf = (c: Category, filter: Where = {}) => rows.filter((r) => r.categoryId === c.id && matches(r, filter))
        return categories
          .filter((c) => c.userPubkey === where.userPubkey)
          .map((c) => {
            const countSelect = include?._count?.select.subscriptions
            return {
              ...c,
              ...(include?._count ? { _count: { subscriptions: subsOf(c, countSelect === true ? {} : countSelect?.where).length } } : {}),
              ...(include?.subscriptions ? { subscriptions: subsOf(c, include.subscriptions.where).map(withRelations) } : {}),
            }
          })
      }),
    },
    feedItem: { count: vi.fn(async () => 1), createMany: vi.fn(async () => ({ count: 0 })) },
    // The array form, whose queries the fake has already run in order
    $transaction: vi.fn(async (queries: Promise<unknown>[]) => Promise.all(queries)),
    preferences,
    userPreference: {
      findUnique: vi.fn(async () => (preferences.prefs ? { ...preferences.prefs } : null)),
      create: vi.fn(async ({ data }: { data: Prefs }) => {
        if (preferences.prefs) {
          throw new Prisma.PrismaClientKnownRequestError('Unique constraint failed on the fields: (`userPubkey`)', {
            code: 'P2002',
            clientVersion: '5.22.0',
          })
        }
        preferences.prefs = { updatedAt: new Date(), ...data }
        return { ...preferences.prefs }
      }),
      upsert: vi.fn(async (args: { create: Prefs; update: Prefs }) => {
        preferences.prefs = preferences.prefs
          ? { ...preferences.prefs, updatedAt: new Date(), ...args.update }
          : { updatedAt: new Date(), ...args.create }
        return args
      }),
      updateMany: vi.fn(async ({ where, data }: { where: Where; data: Prefs }) => {
        if (!preferences.prefs || !prefsMatch(preferences.prefs, where)) return { count: 0 }
        Object.assign(preferences.prefs, { updatedAt: new Date() }, data)
        return { count: 1 }
      }),
    },
    subscription: {
      findMany: vi.fn(async ({ where }: { where: Where }) => rows.filter((r) => matches(r, where)).map(withRelations)),
      findUnique: vi.fn(async ({ where }: { where: { id?: string; userPubkey_feedId?: { userPubkey: string; feedId: string } } }) => {
        await tick()
        const row = where.id ? rows.find((r) => r.id === where.id) : byKey(where.userPubkey_feedId!)
        return row ? { ...row } : null
      }),
      create: vi.fn(async ({ data }: { data: Partial<Row> }) => {
        if (byKey(data as never)) throw new Error('P2002 Unique constraint failed on Subscription')
        const row = newRow(data)
        rows.push(row)
        return row
      }),
      update: vi.fn(async ({ where, data }: { where: { id: string }; data: Partial<Row> }) => {
        const row = rows.find((r) => r.id === where.id)
        if (!row) throw new Error('P2025 Record not found')
        return touch(row, data)
      }),
      updateMany: vi.fn(async ({ where, data }: { where: Where; data: Partial<Row> }) => {
        const hit = rows.filter((r) => matches(r, where, categories))
        for (const row of hit) touch(row, data)
        return { count: hit.length }
      }),
      upsert: vi.fn(async ({ where, create, update }: {
        where: { userPubkey_feedId: { userPubkey: string; feedId: string } }
        create: Partial<Row>
        update: Partial<Row>
      }) => {
        const row = byKey(where.userPubkey_feedId)
        if (row) return Object.keys(update).length ? touch(row, update) : row
        const created = newRow(create)
        rows.push(created)
        return created
      }),
    },
  }
}

export const rss = (id: string, url: string, extra: Partial<Feed> = {}): Feed =>
  ({ id, type: 'RSS', url, npub: null, title: id, isActive: false, lastFetchedAt: null, ...extra })
export const feedA = rss('feed-a', URL_A)
export const feedB = rss('feed-b', URL_B)
export const mainFeed: Feed = { id: 'main', type: 'NOSTR', url: null, npub: NPUB, title: 'Alice', isActive: false, lastFetchedAt: null }
export const videoFeed: Feed = { id: 'video', type: 'NOSTR_VIDEO', url: null, npub: NPUB, title: 'Alice (Videos)', isActive: false, lastFetchedAt: null }
export const APPLIED = new Date('2026-11-01T00:00:00Z')
export const LIST_AT = Date.parse('2026-11-15T00:00:00Z') / 1000
export const BEFORE = new Date((LIST_AT - 3600) * 1000)
export const AFTER = new Date((LIST_AT + 3600) * 1000)

export function row(feedId: string, extra: Partial<Row> = {}): Row {
  return {
    id: `sub-${feedId}`,
    userPubkey: PUBKEY,
    feedId,
    tags: ['old'],
    categoryId: 'cat-old',
    deletedAt: null,
    readListAppliedAt: APPLIED,
    organizedAt: null,
    updatedAt: BEFORE,
    ...extra,
  }
}

export function category(id: string, name: string, extra: Partial<Category> = {}): Category {
  return { id, userPubkey: PUBKEY, name, color: null, icon: null, sortOrder: 0, styledAt: null, updatedAt: BEFORE, ...extra }
}
