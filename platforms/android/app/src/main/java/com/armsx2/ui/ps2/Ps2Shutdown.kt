package com.armsx2.ui.ps2

import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import kotlinx.coroutines.delay

/**
 * Leaving PS2 Mode the way a console is switched between systems: the PS2's screen goes dark as
 * it does when it powers off, a moment of black, and the library comes up
 * after it (this fork ships no intro video). [start] runs it; the overlay ([Ps2ShutdownOverlay]) sits above every
 * screen, so it stays up while PS2 Mode ends behind it.
 */
object Ps2Shutdown {
    val running = mutableStateOf(false)

    fun start() {
        if (running.value) return
        running.value = true
        // The menu's music fades as its screen goes dark.
        Ps2Music.stop()
    }
}


/** The leaving sequence, over everything while it runs. Hosted once, by WindowImpl. */
@Composable
fun Ps2ShutdownOverlay() {
    if (!Ps2Shutdown.running.value) return
    val dark = remember { Animatable(0f) }

    // The pad does nothing to the menu going dark behind it.
    DisposableEffect(Unit) {
        Ps2Input.clear()
        onDispose { Ps2Input.clear() }
    }
    LaunchedEffect(Unit) {
        dark.animateTo(1f, tween(1300, easing = FastOutSlowInEasing))
        // Black: PS2 Mode ends behind it, then the library fades in.
        Ps2Mode.exit()
        delay(700)
        dark.animateTo(0f, tween(700, easing = FastOutSlowInEasing))
        Ps2Shutdown.running.value = false
    }

    Box(
        Modifier
            .fillMaxSize()
            .graphicsLayer { alpha = dark.value }
            .background(Color.Black),
    )
}
