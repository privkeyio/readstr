import { beforeEach, describe, expect, it, type Mock, vi } from 'vitest'
import { feedRouter, SUBSCRIPTION_LIST_LEASE_MS } from '@/server/api/routers/feed'
import { __resetRateLimitForTests } from '@/server/rate-limit'
import {
  BEFORE,
  type Category,
  category,
  ctx,
  fakeDb,
  feedA,
  feedB,
  LIST_AT,
  PUBKEY,
  row,
  type Row,
  rss,
  tick,
  URL_A,
  URL_B,
  type Where,
} from '@/server/test-support/fake-db'

vi.mock('@/lib/feed-discovery', () => ({
  discoverFeed: vi.fn(async (url: string) => ({ found: true, feedUrl: url, title: 'Example' })),
}))

vi.mock('@/lib/rss-parser', () => ({
  fetchAndParseFeed: vi.fn(async () => ({ title: 'Example', items: [] })),
}))

vi.mock('@/lib/nostr-sync', async (importOriginal) => ({
  ...(await importOriginal<typeof import('@/lib/nostr-sync')>()),
  fetchSubscriptionListFromServer: vi.fn(),
}))

const { fetchSubscriptionListFromServer } = await import('@/lib/nostr-sync')
const { discoverFeed } = await import('@/lib/feed-discovery')
const { fetchAndParseFeed } = await import('@/lib/rss-parser')

beforeEach(() => {
  __resetRateLimitForTests()
  vi.mocked(fetchSubscriptionListFromServer).mockReset()
  vi.mocked(discoverFeed).mockClear()
  vi.mocked(fetchAndParseFeed).mockClear()
  vi.restoreAllMocks()
  vi.useRealTimers()
})

// Stress tests for the claim getFeeds takes on the user's subscription list
// before applying it, so that concurrent pulls never apply lists at once and an
// older list never lands over a newer one.

const URL_C = 'https://c.example/feed.xml'
const feedC = rss('feed-c', URL_C)

type Db = ReturnType<typeof fakeDb>
type ListResult = Awaited<ReturnType<typeof fetchSubscriptionListFromServer>>

const sync = (db: unknown, input: { forceSync?: boolean } = { forceSync: true }) =>
  feedRouter.createCaller(ctx(db)).getFeeds(input)

function listAt(createdAt: number, extra: { rss?: string[] } = {}): ListResult {
  return {
    success: true,
    data: {
      rss: extra.rss ?? [URL_A],
      nostr: [],
      tags: { [URL_A]: [`t${createdAt}`] },
      categories: { [URL_A]: { name: `c${createdAt}` } },
    } as never,
    createdAt,
  }
}

function mulberry32(seed: number) {
  let a = seed >>> 0
  return () => {
    a = (a + 0x6d2b79f5) >>> 0
    let t = a
    t = Math.imul(t ^ (t >>> 15), t | 1)
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61)
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296
  }
}

const TABLES = ['userPreference', 'subscription', 'category', 'feed', 'feedItem'] as const

// Wraps every mocked db call with an optional hook before and after it runs.
function instrument(
  db: Db,
  hooks: {
    before?: (name: string, args: unknown[]) => Promise<void> | void
    after?: (name: string, args: unknown[]) => Promise<void> | void
  },
) {
  for (const table of TABLES) {
    const t = db[table] as unknown as Record<string, Mock<(...args: unknown[]) => unknown>>
    for (const [op, fn] of Object.entries(t)) {
      const orig = fn.getMockImplementation()!
      fn.mockImplementation(async (...args: unknown[]) => {
        await hooks.before?.(`${table}.${op}`, args)
        const result = await orig(...args)
        await hooks.after?.(`${table}.${op}`, args)
        return result
      })
    }
  }
}

function categoryName(categories: Category[], id: string | null) {
  return categories.find((c) => c.id === id)?.name ?? null
}

describe('claim stress: random interleavings of concurrent pulls', () => {
  const SEEDS = Array.from({ length: 40 }, (_, i) => i + 1)

  it.each(SEEDS)('seed %i keeps one applier at a time, a monotonic watermark, and the list at the watermark applied', async (seed) => {
    vi.spyOn(console, 'error').mockImplementation(() => {})
    vi.spyOn(console, 'log').mockImplementation(() => {})
    const rand = mulberry32(seed)
    const pause = async () => {
      const n = Math.floor(rand() * 3)
      for (let i = 0; i < n; i++) await tick()
    }
    const rows = [row('feed-a')]
    const categories: Category[] = []
    const feeds = [feedA]
    const db = fakeDb(feeds, rows, categories)
    const state = db.preferences
    if (rand() < 0.5) state.prefs = { userPubkey: PUBKEY, updatedAt: BEFORE }

    const watermarks: bigint[] = []
    const takeovers: string[] = []
    let lastToken: unknown = null
    const tagWrites: number[] = []
    const observe = () => {
      const w = state.prefs?.lastSubscriptionSyncCreatedAt as bigint | undefined
      if (w != null && (watermarks.length === 0 || watermarks[watermarks.length - 1] !== w)) watermarks.push(w)
      const token = state.prefs?.subscriptionListClaimToken ?? null
      if (lastToken !== null && token !== null && token !== lastToken) takeovers.push(`${String(lastToken)} -> ${String(token)}`)
      lastToken = token
    }
    instrument(db, {
      before: async (name, args) => {
        await pause()
        if (name === 'subscription.updateMany') {
          const a = args[0] as { where: Where; data: Partial<Row> }
          const ids = a.where.feedId
          const hitsA = typeof ids === 'string' ? ids === 'feed-a' : (ids as { in: string[] } | undefined)?.in.includes('feed-a')
          if (hitsA && a.data.tags) tagWrites.push(Number(a.data.tags[0]!.slice(1)))
        }
      },
      after: async () => {
        observe()
        await pause()
      },
    })

    const N = 3 + Math.floor(rand() * 6)
    const createdAts = Array.from({ length: N }, () => LIST_AT + Math.floor(rand() * 6) * 60)
    let call = 0
    vi.mocked(fetchSubscriptionListFromServer).mockImplementation(async () => {
      const c = createdAts[call++ % N]!
      await pause()
      return listAt(c, { rss: c % 120 === 0 ? [URL_A, URL_C] : [URL_A] })
    })
    vi.mocked(discoverFeed).mockImplementation(async (url: string) => {
      await pause()
      return { found: true, feedUrl: url, title: 'Example' } as never
    })

    await Promise.all(Array.from({ length: N }, () => sync(db)))
    observe()

    expect(takeovers).toEqual([])
    for (let i = 1; i < watermarks.length; i++) expect(watermarks[i]! > watermarks[i - 1]!).toBe(true)
    for (let i = 1; i < tagWrites.length; i++) expect(tagWrites[i]!).toBeGreaterThan(tagWrites[i - 1]!)
    expect(state.prefs).toMatchObject({ subscriptionListClaimToken: null, subscriptionListClaimUntil: null })
    const w = state.prefs!.lastSubscriptionSyncCreatedAt as bigint | undefined
    expect(w).toBeDefined()
    expect(Number(w)).toBeLessThanOrEqual(Math.max(...createdAts))
    expect(rows[0]!.tags).toEqual([`t${w}`])
    expect(categoryName(categories, rows[0]!.categoryId)).toBe(`c${w}`)
    expect(rows.filter((r) => r.feedId === 'feed-a')).toHaveLength(1)

    // A quiescent pull of the newest list catches up with any list skipped
    const newest = Math.max(...createdAts)
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(newest))
    await sync(db)
    expect(rows[0]!.tags).toEqual([`t${newest}`])
    expect(state.prefs!.lastSubscriptionSyncCreatedAt).toBe(BigInt(newest))
  })
})

describe('claim stress: created_at edge values', () => {
  const now = () => Math.floor(Date.now() / 1000)

  it.each([
    ['negative', -1],
    ['negative zero float', -0.5],
    ['fractional', LIST_AT + 0.25],
    ['2^53 + 2', 2 ** 53 + 2],
    ['1e300', 1e300],
    ['NaN', Number.NaN],
    ['Infinity', Number.POSITIVE_INFINITY],
    ['a numeric string', String(LIST_AT) as unknown as number],
    ['beyond the allowed skew', 0],
  ])('takes no claim for a %s created_at', async (label, raw) => {
    vi.spyOn(console, 'error').mockImplementation(() => {})
    const createdAt = label === 'beyond the allowed skew' ? now() + 601 : raw
    const rows = [row('feed-a')]
    const db = fakeDb([feedA], rows)
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(createdAt as number))

    await sync(db)

    expect(db.userPreference.create).not.toHaveBeenCalled()
    expect(db.userPreference.updateMany).not.toHaveBeenCalled()
    expect(rows[0]!.tags).toEqual(['old'])
    expect(db.preferences.prefs).not.toHaveProperty('lastSubscriptionSyncCreatedAt')
    expect(db.preferences.prefs?.subscriptionListClaimToken ?? null).toBeNull()
  })

  it('applies a list dated 0 once and treats a second list dated 0 as stale', async () => {
    const rows = [row('feed-a')]
    const db = fakeDb([feedA], rows)
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(0))

    await sync(db)
    expect(rows[0]!.tags).toEqual(['t0'])
    expect(db.preferences.prefs).toMatchObject({ lastSubscriptionSyncCreatedAt: BigInt(0), subscriptionListClaimToken: null })

    rows[0]!.tags = ['local']
    await sync(db)
    expect(rows[0]!.tags).toEqual(['local'])

    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(1))
    await sync(db)
    expect(rows[0]!.tags).toEqual(['t1'])
    expect(db.preferences.prefs!.lastSubscriptionSyncCreatedAt).toBe(BigInt(1))
  })

  it('accepts a list inside the future skew, which then holds off a correctly dated newer edit until real time passes it', async () => {
    const rows = [row('feed-a')]
    const db = fakeDb([feedA], rows)
    const future = now() + 500
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(future))
    await sync(db)
    expect(db.preferences.prefs!.lastSubscriptionSyncCreatedAt).toBe(BigInt(future))

    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(now()))
    await sync(db)
    expect(rows[0]!.tags).toEqual([`t${future}`])
  })

  it('treats a stored watermark beyond 2^53 as newer than any list', async () => {
    const rows = [row('feed-a')]
    const db = fakeDb([feedA], rows)
    db.preferences.prefs = { userPubkey: PUBKEY, updatedAt: BEFORE, lastSubscriptionSyncCreatedAt: BigInt('9223372036854775807') }
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(now()))

    await sync(db)

    expect(rows[0]!.tags).toEqual(['old'])
    expect(db.userPreference.updateMany).not.toHaveBeenCalled()
  })
})

describe('claim stress: the create race when no preference row exists', () => {
  it.each([
    ['the older list creates the row', LIST_AT, LIST_AT + 60],
    ['the newer list creates the row', LIST_AT + 60, LIST_AT],
    ['both pulls carry the same list', LIST_AT, LIST_AT],
  ])('%s: one pull applies, the other skips, and nothing stays claimed', async (_, first, second) => {
    const rows = [row('feed-a')]
    const categories: Category[] = []
    const db = fakeDb([feedA], rows, categories)
    // Both pulls read no row before either claims
    let reads = 0
    let release!: () => void
    const bothRead = new Promise<void>((r) => (release = r))
    const findUnique = db.userPreference.findUnique.getMockImplementation()!
    db.userPreference.findUnique.mockImplementation(async (...args: unknown[]) => {
      const result = await findUnique(...(args as []))
      if (++reads === 2) release()
      if (reads <= 2) await bothRead
      return result
    })
    vi.mocked(fetchSubscriptionListFromServer)
      .mockResolvedValueOnce(listAt(first))
      .mockResolvedValueOnce(listAt(second))

    await Promise.all([sync(db), sync(db)])

    expect(db.userPreference.create).toHaveBeenCalledTimes(2)
    expect(db.preferences.prefs).toMatchObject({
      lastSubscriptionSyncCreatedAt: BigInt(first),
      subscriptionListClaimToken: null,
      subscriptionListClaimUntil: null,
    })
    expect(rows[0]!.tags).toEqual([`t${first}`])

    // The skipped newer list is taken up by the next pull
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(Math.max(first, second)))
    await sync(db)
    expect(rows[0]!.tags).toEqual([`t${Math.max(first, second)}`])
  })

  it('a create that commits and then reports an error releases its own claim and still reports the error', async () => {
    const errors = vi.spyOn(console, 'error').mockImplementation(() => {})
    const rows = [row('feed-a')]
    const db = fakeDb([feedA], rows)
    const failure = new Error('connection reset after commit')
    const create = db.userPreference.create.getMockImplementation()!
    db.userPreference.create.mockImplementationOnce(async (args) => {
      await create(args)
      throw failure
    })
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(LIST_AT))

    await sync(db)

    expect(errors).toHaveBeenCalledWith('❌ Auto-sync failed:', failure)
    expect(rows[0]!.tags).toEqual(['old'])
    expect(db.preferences.prefs).toMatchObject({ subscriptionListClaimToken: null, subscriptionListClaimUntil: null })

    await sync(db)
    expect(rows[0]!.tags).toEqual([`t${LIST_AT}`])
  })

  it('a claim update that commits and then reports an error releases the claim and still reports the error', async () => {
    const errors = vi.spyOn(console, 'error').mockImplementation(() => {})
    const rows = [row('feed-a')]
    const db = fakeDb([feedA], rows)
    db.preferences.prefs = { userPubkey: PUBKEY, updatedAt: BEFORE }
    const failure = new Error('connection reset after commit')
    const updateMany = db.userPreference.updateMany.getMockImplementation()!
    db.userPreference.updateMany.mockImplementationOnce(async (args) => {
      await updateMany(args)
      throw failure
    })
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(LIST_AT))

    await sync(db)

    expect(errors).toHaveBeenCalledWith('❌ Auto-sync failed:', failure)
    expect(rows[0]!.tags).toEqual(['old'])
    expect(db.preferences.prefs).toMatchObject({ subscriptionListClaimToken: null, subscriptionListClaimUntil: null })

    await sync(db)
    expect(rows[0]!.tags).toEqual([`t${LIST_AT}`])
  })
})

describe('claim stress: a throw at every await point', () => {
  // A list that exercises every write: a new feed found by discovery, a
  // category created, a revive, a tag change, a move and a restyle.
  const richList = (): ListResult => ({
    success: true,
    data: {
      rss: [URL_A, URL_B, URL_C],
      nostr: [],
      tags: { [URL_A]: ['ta'], [URL_B]: ['tb'], [URL_C]: ['tc'] },
      categories: {
        [URL_A]: { name: 'News', color: '#f00' },
        [URL_B]: { name: 'News' },
        [URL_C]: { name: 'Fresh' },
      },
    } as never,
    createdAt: LIST_AT,
  })
  const setup = () => {
    const rows = [row('feed-a'), row('feed-b', { deletedAt: BEFORE })]
    const categories = [category('cat-news', 'News')]
    const db = fakeDb([feedA, feedB], rows, categories)
    db.preferences.prefs = { userPubkey: PUBKEY, updatedAt: BEFORE }
    return { db, rows, categories }
  }

  function trace() {
    const { db } = setup()
    const calls: string[] = []
    instrument(db, { before: (name) => void calls.push(name) })
    return { db, calls }
  }

  it.each(['before', 'after'] as const)('releases the claim and never advances the watermark early, failing %s each call', async (when) => {
    const errors = vi.spyOn(console, 'error').mockImplementation(() => {})
    vi.spyOn(console, 'log').mockImplementation(() => {})
    vi.mocked(fetchSubscriptionListFromServer).mockImplementation(async () => richList())

    const { db: probe, calls } = trace()
    await sync(probe)
    expect(probe.preferences.prefs!.lastSubscriptionSyncCreatedAt).toBe(BigInt(LIST_AT))
    // The claim, the watermark and the release, each kept by its first write
    const prefWrites = calls.flatMap((c, i) => (c === 'userPreference.updateMany' ? [i] : []))
    expect(prefWrites).toHaveLength(3)
    const [, watermarkAt] = prefWrites as [number, number, number]
    expect(calls.indexOf('userPreference.upsert')).toBeGreaterThan(watermarkAt)

    for (let k = 0; k < calls.length; k++) {
      const { db, rows } = setup()
      let n = 0
      let thrown = ''
      const fail = (name: string) => {
        if (n++ === k) {
          thrown = name
          throw new Error(`injected at ${k} ${name}`)
        }
      }
      instrument(db, when === 'before' ? { before: fail } : { after: fail })
      errors.mockClear()

      // Past the sync, a failure reaches the caller from the feed listing itself
      await sync(db).catch((e: Error) => expect(e.message).toContain(`injected at ${k}`))
      const aborted = errors.mock.calls.some(([m]) => m === '❌ Auto-sync failed:')

      const prefs = db.preferences.prefs!
      const advanced = prefs.lastSubscriptionSyncCreatedAt !== undefined
      // A failed release is left to the lease, as releaseSubscriptionList says.
      // A claim write that commits and then reports an error is released by
      // claimSubscriptionList, so it holds nothing either.
      const releaseWrite = thrown === 'userPreference.updateMany' && k > watermarkAt
      if (!releaseWrite) {
        expect(prefs.subscriptionListClaimToken ?? null, `claim leaked at ${k} ${thrown}`).toBeNull()
      }
      // The watermark only ever covers a list applied in full
      if (advanced) {
        const where = `${k} ${thrown}`
        expect(rows.find((r) => r.feedId === 'feed-a')!.tags, where).toEqual(['ta'])
        expect(rows.find((r) => r.feedId === 'feed-b'), where).toMatchObject({ deletedAt: null, tags: ['tb'] })
        expect(rows.find((r) => r.feedId !== 'feed-a' && r.feedId !== 'feed-b'), where).toMatchObject({ tags: ['tc'], deletedAt: null })
        expect(k >= watermarkAt || when === 'after', where).toBe(true)
      }
      if (aborted && k < watermarkAt) {
        // updatedAt must let the next getFeeds pull again
        expect((prefs.updatedAt as Date).getTime(), `updatedAt not kept at ${k} ${thrown}`).toBeLessThan(Date.now() - 15 * 60_000)
      }
    }
  })
})

describe('claim stress: a lease that runs out mid-apply', () => {
  // Pull A applies the older list; it stalls after claiming for longer than its
  // lease, pull B takes over with the newer list and finishes, and then A
  // resumes.
  async function staleHolder(stallAt: 'category.findMany' | 'discoverFeed') {
    vi.useFakeTimers({ toFake: ['Date'] })
    const warnings = vi.spyOn(console, 'warn').mockImplementation(() => {})
    vi.spyOn(console, 'error').mockImplementation(() => {})
    const rows = [row('feed-a'), row('feed-b', { deletedAt: BEFORE })]
    const categories: Category[] = []
    const feeds = [{ ...feedA }, { ...feedB }]
    const db = fakeDb(feeds, rows, categories)
    const state = db.preferences
    state.prefs = { userPubkey: PUBKEY, updatedAt: BEFORE }

    let resume!: () => void
    const resumed = new Promise<void>((r) => (resume = r))
    let stalled!: () => void
    const isStalled = new Promise<void>((r) => (stalled = r))
    let stalledOnce = false
    const stall = async () => {
      if (stalledOnce) return
      stalledOnce = true
      stalled()
      await resumed
    }
    if (stallAt === 'category.findMany') {
      instrument(db, { before: async (name) => { if (name === 'category.findMany') await stall() } })
    } else {
      vi.mocked(discoverFeed).mockImplementation(async (url: string) => {
        await stall()
        return { found: true, feedUrl: url, title: 'Example' } as never
      })
    }

    const older: ListResult = {
      success: true,
      // The older list still has feed B and feed C, and tags A 'old-list'
      data: { rss: [URL_A, URL_B, URL_C], nostr: [], tags: { [URL_A]: ['old-list'] }, categories: { [URL_A]: { name: 'OldCat' } } } as never,
      createdAt: LIST_AT,
    }
    const newer: ListResult = {
      success: true,
      data: { rss: [URL_A], nostr: [], tags: { [URL_A]: ['new-list'] }, categories: { [URL_A]: { name: 'NewCat' } } } as never,
      createdAt: LIST_AT + 60,
    }
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValueOnce(older).mockResolvedValueOnce(newer)

    const a = sync(db)
    await isStalled
    expect(state.prefs!.subscriptionListClaimToken).toEqual(expect.any(String))
    vi.setSystemTime(Date.now() + SUBSCRIPTION_LIST_LEASE_MS + 1000)

    await sync(db)
    expect(rows[0]).toMatchObject({ tags: ['new-list'] })
    expect(categoryName(categories, rows[0]!.categoryId)).toBe('NewCat')
    expect(state.prefs).toMatchObject({ lastSubscriptionSyncCreatedAt: BigInt(LIST_AT + 60), subscriptionListClaimToken: null })
    const afterNewer = structuredClone({ rows, categories, feeds, prefs: state.prefs })

    resume()
    await a
    return { db, rows, categories, feeds, state, newer, afterNewer, warnings }
  }

  it.each(['category.findMany', 'discoverFeed'] as const)(
    'the stale holder writes nothing more once its claim was taken over, stalled at %s',
    async (stallAt) => {
      const { rows, categories, feeds, state, afterNewer, warnings } = await staleHolder(stallAt)

      expect({ rows, categories, feeds, prefs: state.prefs }).toEqual(afterNewer)
      expect(categories.map((c) => c.name)).not.toContain('OldCat')
      expect(warnings).toHaveBeenCalledWith(expect.stringContaining('older subscription list'), expect.any(String))
    },
  )

  it('keeps the newer list applied, and a later pull of it leaves it so', async () => {
    const { db, rows, newer } = await staleHolder('category.findMany')
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(newer)

    await sync(db)

    expect(rows[0]).toMatchObject({ tags: ['new-list'] })
  })

  it('a stale holder slowed by discovery leaves the newer list in place', async () => {
    const { rows } = await staleHolder('discoverFeed')
    expect(rows[0]).toMatchObject({ tags: ['new-list'] })
  })

  it('renews the lease through an apply that outlasts it, so no other pull takes the list over, keeping the last sync time', async () => {
    vi.useFakeTimers({ toFake: ['Date'] })
    vi.spyOn(console, 'error').mockImplementation(() => {})
    const urls = Array.from({ length: 6 }, (_, i) => `https://slow${i}.example/feed.xml`)
    const rows = [row('feed-a')]
    const db = fakeDb([{ ...feedA }], rows)
    const state = db.preferences
    state.prefs = { userPubkey: PUBKEY, updatedAt: BEFORE }
    const startedAt = Date.now()
    const seen: Array<{ leased: boolean; updatedAt: Date }> = []
    let rivalRan = false
    vi.mocked(discoverFeed).mockImplementation(async (url: string) => {
      // Each lookup takes most of a lease, longer than the renewal interval
      vi.setSystemTime(Date.now() + SUBSCRIPTION_LIST_LEASE_MS - 60_000)
      const until = state.prefs!.subscriptionListClaimUntil as Date
      seen.push({ leased: until.getTime() > Date.now(), updatedAt: state.prefs!.updatedAt as Date })
      if (url === urls[4] && !rivalRan) {
        rivalRan = true
        await sync(db)
      }
      return { found: true, feedUrl: url, title: 'Example' } as never
    })
    vi.mocked(fetchSubscriptionListFromServer)
      .mockResolvedValueOnce({ success: true, data: { rss: [URL_A, ...urls], nostr: [], tags: { [URL_A]: ['slow'] }, categories: {} } as never, createdAt: LIST_AT })
      .mockResolvedValueOnce(listAt(LIST_AT + 60))

    await sync(db)

    expect(Date.now() - startedAt).toBeGreaterThan(3 * SUBSCRIPTION_LIST_LEASE_MS)
    // The lease was still running whenever a lookup ended, and the renewals
    // kept the last sync time until the rival pull recorded its own
    expect(seen).toHaveLength(urls.length)
    expect(seen.every(({ leased }) => leased)).toBe(true)
    expect(seen.slice(0, 5).every(({ updatedAt }) => updatedAt.getTime() === BEFORE.getTime())).toBe(true)
    // The rival pull was refused, so the slow pull's list applied in full
    expect(rows[0]).toMatchObject({ tags: ['slow'] })
    expect(rows.filter((r) => r.deletedAt === null)).toHaveLength(1 + urls.length)
    expect(state.prefs).toMatchObject({
      lastSubscriptionSyncCreatedAt: BigInt(LIST_AT),
      subscriptionListClaimToken: null,
      subscriptionListClaimUntil: null,
    })
  })

  it('renews the lease through a run of feeds that are not found, which write nothing, so no other pull takes the list over', async () => {
    vi.useFakeTimers({ toFake: ['Date'] })
    vi.spyOn(console, 'error').mockImplementation(() => {})
    const urls = Array.from({ length: 6 }, (_, i) => `https://dead${i}.example/feed.xml`)
    const rows = [row('feed-a')]
    const db = fakeDb([{ ...feedA }], rows)
    const state = db.preferences
    state.prefs = { userPubkey: PUBKEY, updatedAt: BEFORE }
    const seen: boolean[] = []
    let rivalRan = false
    vi.mocked(discoverFeed).mockImplementation(async (url: string) => {
      // Each lookup takes most of a lease, and the first four find nothing
      vi.setSystemTime(Date.now() + SUBSCRIPTION_LIST_LEASE_MS - 60_000)
      seen.push((state.prefs!.subscriptionListClaimUntil as Date).getTime() > Date.now())
      if (url === urls[4] && !rivalRan) {
        rivalRan = true
        await sync(db)
      }
      return (urls.indexOf(url) < 4 ? { found: false } : { found: true, feedUrl: url, title: 'Example' }) as never
    })
    vi.mocked(fetchSubscriptionListFromServer)
      .mockResolvedValueOnce({ success: true, data: { rss: [URL_A, ...urls], nostr: [], tags: { [URL_A]: ['slow'] }, categories: {} } as never, createdAt: LIST_AT })
      .mockResolvedValueOnce(listAt(LIST_AT + 60))

    await sync(db)

    expect(seen).toHaveLength(urls.length)
    expect(seen.every(Boolean)).toBe(true)
    // The rival pull was refused, so the slow pull's list applied, with only
    // the two feeds that were found added
    expect(rows[0]).toMatchObject({ tags: ['slow'] })
    expect(rows.filter((r) => r.deletedAt === null)).toHaveLength(1 + 2)
    expect(state.prefs).toMatchObject({ subscriptionListClaimToken: null, subscriptionListClaimUntil: null })
  })
})

describe('claim stress: forceSync loops', () => {
  const tagUpdates = (db: Db) =>
    db.subscription.updateMany.mock.calls.filter(([a]) => (a as { data: Partial<Row> }).data.tags)

  it('applies one list once across 50 sequential forced pulls and holds no claim after', async () => {
    const rows = [row('feed-a')]
    const db = fakeDb([feedA], rows)
    vi.mocked(fetchSubscriptionListFromServer).mockResolvedValue(listAt(LIST_AT))

    for (let i = 0; i < 50; i++) await sync(db)

    expect(tagUpdates(db)).toHaveLength(1)
    expect(db.userPreference.updateMany).toHaveBeenCalledTimes(2)
    expect(db.preferences.prefs).toMatchObject({ lastSubscriptionSyncCreatedAt: BigInt(LIST_AT), subscriptionListClaimToken: null })
  })

  it('never moves the watermark back across 60 forced pulls of shuffled lists', async () => {
    const rows = [row('feed-a')]
    const db = fakeDb([feedA], rows)
    const rand = mulberry32(7)
    let max = -1
    for (let i = 0; i < 60; i++) {
      const c = LIST_AT + Math.floor(rand() * 20) * 60
      vi.mocked(fetchSubscriptionListFromServer).mockResolvedValueOnce(listAt(c))
      await sync(db)
      max = Math.max(max, c)
      expect(db.preferences.prefs!.lastSubscriptionSyncCreatedAt).toBe(BigInt(max))
      expect(rows[0]!.tags).toEqual([`t${max}`])
    }
  })

  it('lets exactly one of 25 concurrent forced pulls of one list apply it', async () => {
    const rows = [row('feed-a')]
    const db = fakeDb([feedA], rows)
    vi.mocked(fetchSubscriptionListFromServer).mockImplementation(async () => {
      await tick()
      return listAt(LIST_AT)
    })

    await Promise.all(Array.from({ length: 25 }, () => sync(db)))

    expect(tagUpdates(db)).toHaveLength(1)
    expect(db.preferences.prefs).toMatchObject({ lastSubscriptionSyncCreatedAt: BigInt(LIST_AT), subscriptionListClaimToken: null })
  })
})
