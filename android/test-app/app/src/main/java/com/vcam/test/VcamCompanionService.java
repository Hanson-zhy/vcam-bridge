package com.vcam.test;

import android.companion.CompanionDeviceService;
import android.util.Log;

/**
 * 伴随设备服务。
 *
 * 它的存在本身比它做什么更重要：Android 通过「应用是否声明了带
 * android.companion.CompanionDeviceService action 的服务」来判断
 * 该应用是否有资格持有伴随设备相关角色（例如
 * android.app.role.COMPANION_DEVICE_APP_STREAMING）。
 *
 * 没有这个服务，`cmd role add-role-holder` 会直接拒绝：
 *   Package does not qualify for the role
 *
 * 而只有持有该类角色的应用，才拿得到 internal|role 级的
 * android.permission.CREATE_VIRTUAL_DEVICE，进而创建虚拟设备与虚拟相机。
 */
public class VcamCompanionService extends CompanionDeviceService {

    private static final String TAG = "VcamCompanion";

    @Override
    public void onDeviceAppeared(String associationId) {
        Log.i(TAG, "onDeviceAppeared associationId=" + associationId);
    }

    @Override
    public void onDeviceDisappeared(String associationId) {
        Log.i(TAG, "onDeviceDisappeared associationId=" + associationId);
    }
}
