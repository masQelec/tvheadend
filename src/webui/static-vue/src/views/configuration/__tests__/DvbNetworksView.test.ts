// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Tvheadend contributors

/*
 * DvbNetworksView — the Force Scan toolbar action. The grid, the
 * toolbar and the dialogs are stubs from the grid view test utils.
 */
import { describe, expect, it, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import DvbNetworksView from '../DvbNetworksView.vue'

const stubs = await vi.hoisted(() => import('@/test/__helpers__/gridViewTestUtils'))
vi.mock('@/components/IdnodeGrid.vue', () => stubs.idnodeGridWithToolbar)
vi.mock('@/components/ActionMenu.vue', () => stubs.actionMenu)
vi.mock('@/components/IdnodeEditor.vue', () => stubs.emptyComponent)
vi.mock('@/components/IdnodePickClassDialog.vue', () => stubs.emptyComponent)
vi.mock('vue-router', () => stubs.vueRouter)
vi.mock('@/composables/useConfirmDialog', () => stubs.confirmDialog)
vi.mock('@/composables/useToastNotify', () => stubs.toastNotify)
vi.mock('@/api/client', () => stubs.apiClient)

stubs.resetEachTest()

describe('DvbNetworksView playlist reload', () => {
  it('disables reload for unsupported selection', () => {
    stubs.captured.selection = [{ uuid: 'dvb' }]
    mount(DvbNetworksView)
    expect(stubs.toolbarAction('refetch').disabled).toBe(true)
  })
  it('requests reload without forcing a scan', async () => {
    stubs.captured.selection = [{ uuid: 'iptv', can_refetch: true }]
    mount(DvbNetworksView)
    const action = stubs.toolbarAction('refetch')
    expect(action.disabled).toBe(false)
    await action.onClick?.()
    await flushPromises()
    expect(stubs.apiMock).toHaveBeenCalledWith('mpegts/network/refetch', { uuid: JSON.stringify(['iptv']) })
    expect(stubs.toast.success).toHaveBeenCalledWith('Playlist reload requested on 1 network.')
  })
})

describe('DvbNetworksView Force Scan', () => {
  stubs.runForceScanTests({
    view: DvbNetworksView,
    actionId: 'scan',
    endpoint: 'mpegts/network/scan',
    toasts: ['Scan started on 1 network.', 'Scan started on 2 networks.'],
    failPrefix: 'Failed to start scan',
  })
})
