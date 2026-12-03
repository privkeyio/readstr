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
