import { describe, expect, it, vi } from 'vitest'
import { QueryClient, QueryObserver } from '@tanstack/react-query'

function deferred<T>() {
  let resolve!: (value: T) => void
  const promise = new Promise<T>((r) => (resolve = r))
  return { promise, resolve }
}

function setup() {
  const client = new QueryClient()
  const responses = [deferred<string>(), deferred<string>()]
  let calls = 0
  const queryFn = vi.fn(() => responses[calls++]!.promise)
  const onError = vi.fn()
  const observer = new QueryObserver(client, { queryKey: ['items'], queryFn, retry: false, onError })
  const unsubscribe = observer.subscribe(() => {})
  return { client, responses, queryFn, onError, unsubscribe }
}

describe('refetching a query whose first request is in flight', () => {
  it('reuses the stale request when only invalidated', async () => {
    const { client, responses, queryFn, unsubscribe } = setup()
    const refetch = client.invalidateQueries({ queryKey: ['items'] })
    expect(queryFn).toHaveBeenCalledTimes(1)
    responses[0]!.resolve('old')
    await refetch
    expect(client.getQueryData(['items'])).toBe('old')
    unsubscribe()
  })

  it('starts a new request when cancelled before invalidating', async () => {
    const { client, responses, queryFn, onError, unsubscribe } = setup()
    await client.cancelQueries({ queryKey: ['items'] })
    const state = client.getQueryState(['items'])
    expect(state).toMatchObject({ status: 'loading', fetchStatus: 'idle', error: null, data: undefined })
    const refetch = client.invalidateQueries({ queryKey: ['items'] })
    expect(queryFn).toHaveBeenCalledTimes(2)
    responses[0]!.resolve('old')
    responses[1]!.resolve('new')
    await refetch
    expect(client.getQueryData(['items'])).toBe('new')
    expect(onError).not.toHaveBeenCalled()
    unsubscribe()
  })
})
