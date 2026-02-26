package com.leeloo.locker

import android.app.Application

class LockerApplication : Application() {
    companion object {
        init {
            System.loadLibrary("locker")
        }
    }
}