import { beforeEach, describe, expect, it, vi } from 'vitest'
import { feedRouter } from '@/server/api/routers/feed'
import { __resetRateLimitForTests } from '@/server/rate-limit'
import type { SubscriptionLookups } from '@/server/paywall'

const PUBKEY = '3bf0c63fcb93463407af97a5e5ee64fa883d107ef9e558472c4eb9aaaefa459d'

function ctx(db: unknown) {
  return { db: db as never, nostrPubkey: PUBKEY, clientIp: '127.0.0.1', subscriptionLookups: new Map() as SubscriptionLookups }
}

function fakeDb() {
  return {
    subscription: { findMany: vi.fn(async () => [{ feedId: 'feed-1' }, { feedId: 'feed-2' }]) },
    feedItem: { findMany: vi.fn(async () => []) },
  }
}

beforeEach(() => {
  __resetRateLimitForTests()
})

describe('feed.getFeedItems', () => {
  it('lists nothing for an explicit empty feedIds, as from a tags view no feed matches', async () => {
    const db = fakeDb()
    await expect(feedRouter.createCaller(ctx(db)).getFeedItems({ feedIds: [] })).resolves.toEqual({
      items: [],
      nextCursor: undefined,
    })
    expect(db.feedItem.findMany).not.toHaveBeenCalled()
  })

  it('lists nothing when every given feed id is malformed or not subscribed', async () => {
    const db = fakeDb()
    await feedRouter.createCaller(ctx(db)).getFeedItems({ feedIds: ['undefined', 'feed-9'] })
    expect(db.feedItem.findMany).not.toHaveBeenCalled()
  })

  it('scopes to the given subscribed feeds', async () => {
    const db = fakeDb()
    await feedRouter.createCaller(ctx(db)).getFeedItems({ feedIds: ['feed-2', 'feed-9'] })
    expect(db.feedItem.findMany).toHaveBeenCalledWith(
      expect.objectContaining({ where: { feedId: { in: ['feed-2'] } } })
    )
  })

  it('lists every subscribed feed without feedIds', async () => {
    const db = fakeDb()
    await feedRouter.createCaller(ctx(db)).getFeedItems({})
    expect(db.feedItem.findMany).toHaveBeenCalledWith(
      expect.objectContaining({ where: { feedId: { in: ['feed-1', 'feed-2'] } } })
    )
  })
})

type Sub = { userPubkey: string; feedId: string; tags: string[]; categoryId: string | null; deletedAt: Date | null }
type SubWhere = {
  userPubkey?: string
  deletedAt?: null
  tags?: { hasEvery: string[] }
  categoryId?: string | null
}

// Answers subscription.findMany as Postgres would for the where clauses the
// router builds, so the tests check which feeds a view's filter selects.
function viewDb(subs: Sub[]) {
  const matches = (s: Sub, where: SubWhere) =>
    (where.userPubkey === undefined || s.userPubkey === where.userPubkey) &&
    (where.deletedAt === undefined || s.deletedAt === where.deletedAt) &&
    (where.tags === undefined || where.tags.hasEvery.every((t) => s.tags.includes(t))) &&
    (where.categoryId === undefined || s.categoryId === where.categoryId)
  return {
    subscription: {
      findMany: vi.fn(async ({ where }: { where: SubWhere }) =>
        subs.filter((s) => matches(s, where)).map((s) => ({ feedId: s.feedId }))
      ),
    },
    feedItem: { findMany: vi.fn(async () => []) },
  }
}

const OTHER = 'f'.repeat(64)
const sub = (feedId: string, over: Partial<Sub> = {}): Sub => ({
  userPubkey: PUBKEY,
  feedId,
  tags: [],
  categoryId: null,
  deletedAt: null,
  ...over,
})

function scopedIds(db: ReturnType<typeof viewDb>): string[] | undefined {
  const calls = db.feedItem.findMany.mock.calls as unknown as [{ where: { feedId: { in: string[] } } }][]
  return calls[0]?.[0].where.feedId.in
}

describe('feed.getFeedItems for a tags or category view', () => {
  it('lists a tag carried by more feeds than feedIds may hold', async () => {
    const subs = Array.from({ length: 1200 }, (_, i) => sub(`feed-${i}`, { tags: ['news'] }))
    const db = viewDb([...subs, sub('untagged')])
    await feedRouter.createCaller(ctx(db)).getFeedItems({ tags: ['news'] })
    expect(scopedIds(db)).toEqual(subs.map((s) => s.feedId))
  })

  it('lists only feeds carrying every selected tag, as getFeeds does', async () => {
    const db = viewDb([
      sub('both', { tags: ['news', 'tech', 'x'] }),
      sub('news-only', { tags: ['news'] }),
      sub('tech-only', { tags: ['tech'] }),
      sub('case', { tags: ['News', 'tech'] }),
    ])
    const caller = feedRouter.createCaller(ctx(db))
    await caller.getFeedItems({ tags: ['news', 'tech'] })
    expect(scopedIds(db)).toEqual(['both'])
  })

  it('filters subscriptions with the same where clause getFeeds uses for the sidebar', async () => {
    for (const view of [{ tags: ['news', 'tech'] }, { categoryId: 'c' }, { categoryId: 'uncategorized' }]) {
      const db = viewDb([])
      const caller = feedRouter.createCaller(ctx(db))
      await caller.getFeeds({ ...view, autoSync: false })
      await caller.getFeedItems(view)
      const [feedsCall, itemsCall] = db.subscription.findMany.mock.calls
      expect(itemsCall?.[0].where).toEqual(feedsCall?.[0].where)
    }
  })

  it("never lists another user's feeds or unsubscribed feeds for a view", async () => {
    const db = viewDb([
      sub('mine', { tags: ['news'], categoryId: 'c' }),
      sub('theirs', { tags: ['news'], categoryId: 'c', userPubkey: OTHER }),
      sub('dropped', { tags: ['news'], categoryId: 'c', deletedAt: new Date() }),
    ])
    const caller = feedRouter.createCaller(ctx(db))
    await caller.getFeedItems({ tags: ['news'] })
    await caller.getFeedItems({ categoryId: 'c' })
    const calls = db.feedItem.findMany.mock.calls as unknown as [{ where: { feedId: { in: string[] } } }][]
    expect(calls.map(([arg]) => arg.where.feedId.in)).toEqual([['mine'], ['mine']])
  })

  it('lists nothing for a view no subscribed feed matches', async () => {
    const db = viewDb([sub('a', { tags: ['tech'], categoryId: 'c' }), sub('b', { tags: ['news'], userPubkey: OTHER })])
    const caller = feedRouter.createCaller(ctx(db))
    await expect(caller.getFeedItems({ tags: ['news'] })).resolves.toEqual({ items: [], nextCursor: undefined })
    await expect(caller.getFeedItems({ categoryId: 'other' })).resolves.toEqual({ items: [], nextCursor: undefined })
    expect(db.feedItem.findMany).not.toHaveBeenCalled()
  })

  it('lists the feeds in a category, and those in none for "uncategorized"', async () => {
    const db = viewDb([sub('in-c', { categoryId: 'c' }), sub('in-d', { categoryId: 'd' }), sub('none')])
    const caller = feedRouter.createCaller(ctx(db))
    await caller.getFeedItems({ categoryId: 'c' })
    await caller.getFeedItems({ categoryId: 'uncategorized' })
    const calls = db.feedItem.findMany.mock.calls as unknown as [{ where: { feedId: { in: string[] } } }][]
    expect(calls.map(([arg]) => arg.where.feedId.in)).toEqual([['in-c'], ['none']])
  })

  it('treats empty tags or category as no filter, as getFeeds does', async () => {
    const db = viewDb([sub('a', { tags: ['news'] }), sub('b')])
    await feedRouter.createCaller(ctx(db)).getFeedItems({ tags: [], categoryId: '' })
    expect(scopedIds(db)).toEqual(['a', 'b'])
  })

  it('keeps feedIds, unread and paging alongside a view filter', async () => {
    const db = viewDb([sub('a', { tags: ['news'] }), sub('b', { tags: ['news'] }), sub('c')])
    await feedRouter.createCaller(ctx(db)).getFeedItems({
      tags: ['news'],
      feedIds: ['b', 'c'],
      unreadOnly: true,
      limit: 10,
      cursor: 'item-1',
    })
    expect(db.feedItem.findMany).toHaveBeenCalledWith(
      expect.objectContaining({
        where: { feedId: { in: ['b'] }, readItems: { none: { userPubkey: PUBKEY } } },
        take: 11,
        cursor: { id: 'item-1' },
        orderBy: [{ publishedAt: 'desc' }, { id: 'desc' }],
      })
    )
  })

  it('lists a view for a tag of any length, as subscribing stores it', async () => {
    const tag = 'x'.repeat(300)
    await expect(
      feedRouter.createCaller(ctx(viewDb([]))).getFeeds({ tags: [tag], autoSync: false })
    ).resolves.toEqual([])
    const db = viewDb([sub('long', { tags: [tag] }), sub('other')])
    await feedRouter.createCaller(ctx(db)).getFeedItems({ tags: [tag] })
    expect(scopedIds(db)).toEqual(['long'])
  })

  it('refuses oversized view filters and NUL as bad input', async () => {
    const caller = feedRouter.createCaller(ctx(viewDb([])))
    for (const view of [
      { tags: Array.from({ length: 101 }, (_, i) => `t${i}`) },
      { categoryId: 'x'.repeat(101) },
      { tags: ['a\u0000b'] },
      { categoryId: 'c\u0000' },
    ]) {
      await expect(caller.getFeedItems(view)).rejects.toMatchObject({ code: 'BAD_REQUEST' })
      await expect(caller.getFeeds({ ...view, autoSync: false })).rejects.toMatchObject({ code: 'BAD_REQUEST' })
    }
  })

  it('takes the same view filters in getFeeds and getFeedItems', async () => {
    const views = [
      { tags: ['news'] },
      { tags: Array.from({ length: 100 }, (_, i) => `t${i}`) },
      { tags: Array.from({ length: 101 }, (_, i) => `t${i}`) },
      { tags: ['x'.repeat(10_000)] },
      { tags: ['a\u0000'] },
      { categoryId: 'uncategorized' },
      { categoryId: 'x'.repeat(100) },
      { categoryId: 'x'.repeat(101) },
      { categoryId: '\u0000' },
    ]
    for (const view of views) {
      const caller = feedRouter.createCaller(ctx(viewDb([])))
      const feeds = await caller.getFeeds({ ...view, autoSync: false }).then(() => 'ok', () => 'refused')
      const items = await caller.getFeedItems(view).then(() => 'ok', () => 'refused')
      expect({ view, items }).toEqual({ view, items: feeds })
    }
  })

  it('refuses a fractional page size', async () => {
    const caller = feedRouter.createCaller(ctx(viewDb([sub('a')])))
    await expect(caller.getFeedItems({ limit: 1.5 })).rejects.toMatchObject({ code: 'BAD_REQUEST' })
  })
})
