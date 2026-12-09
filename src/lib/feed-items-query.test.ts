import { describe, expect, it } from 'vitest'
import { feedItemsQuery } from './feed-items-query'

const base = {
  selectedFeed: 'all' as string | null,
  organizationMode: 'tags' as const,
  selectedTags: [] as string[],
  selectedCategoryId: null as string | null,
  feeds: [] as { id: unknown }[],
  feedsLoaded: true,
}

describe('feedItemsQuery', () => {
  it('lists nothing for tags no feed carries', () => {
    expect(feedItemsQuery({ ...base, selectedTags: ['news'] })).toEqual({ state: 'empty' })
  })

  it('asks for the selected tags, not the matching feeds, when some feeds carry them', () => {
    const feeds = [{ id: 'a' }, { id: 'undefined' }, { id: 'b' }]
    expect(feedItemsQuery({ ...base, selectedTags: ['news', 'tech'], feeds })).toEqual({
      state: 'ready',
      input: { tags: ['news', 'tech'] },
    })
  })

  it('asks for the selected tags however many feeds carry them', () => {
    const feeds = Array.from({ length: 1200 }, (_, i) => ({ id: `feed-${i}` }))
    expect(feedItemsQuery({ ...base, selectedTags: ['news'], feeds })).toEqual({
      state: 'ready',
      input: { tags: ['news'] },
    })
  })

  it('asks for the selected category, uncategorized included, when some feeds are in it', () => {
    const feeds = [{ id: 'a' }]
    for (const selectedCategoryId of ['c', 'uncategorized']) {
      expect(feedItemsQuery({ ...base, organizationMode: 'categories', selectedCategoryId, feeds })).toEqual({
        state: 'ready',
        input: { categoryId: selectedCategoryId },
      })
    }
  })

  it('lists nothing when every matching feed id is malformed', () => {
    expect(feedItemsQuery({ ...base, selectedTags: ['news'], feeds: [{ id: 'undefined' }, { id: '' }] })).toEqual({
      state: 'empty',
    })
  })

  it('waits for the feeds of a filtered view instead of listing everything', () => {
    expect(feedItemsQuery({ ...base, selectedTags: ['news'], feedsLoaded: false })).toEqual({ state: 'waiting' })
    expect(
      feedItemsQuery({ ...base, organizationMode: 'categories', selectedCategoryId: 'c', feedsLoaded: false })
    ).toEqual({ state: 'waiting' })
  })

  it('lists everything without a filter, loaded or not', () => {
    expect(feedItemsQuery(base)).toEqual({ state: 'ready', input: {} })
    expect(feedItemsQuery({ ...base, feedsLoaded: false })).toEqual({ state: 'ready', input: {} })
  })

  it('lists nothing for a category no feed is in', () => {
    expect(feedItemsQuery({ ...base, organizationMode: 'categories', selectedCategoryId: 'c' })).toEqual({
      state: 'empty',
    })
  })

  it('ignores the selection that does not belong to the organization mode', () => {
    expect(feedItemsQuery({ ...base, selectedCategoryId: 'c' })).toEqual({ state: 'ready', input: {} })
    expect(feedItemsQuery({ ...base, organizationMode: 'categories', selectedTags: ['news'] })).toEqual({
      state: 'ready',
      input: {},
    })
  })

  it('queries a single selected feed directly', () => {
    expect(feedItemsQuery({ ...base, selectedFeed: 'f', selectedTags: ['news'], feedsLoaded: false })).toEqual({
      state: 'ready',
      input: { feedId: 'f' },
    })
    expect(feedItemsQuery({ ...base, selectedFeed: 'undefined' })).toEqual({ state: 'ready', input: {} })
  })
})
