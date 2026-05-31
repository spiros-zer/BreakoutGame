package com.breakout.game

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Typeface
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView

/**
 * The primary game view. Owns the [SurfaceView], the game-loop thread, all rendering,
 * and the thread-safe touch-input handshake with the C++ engine.
 *
 * ## Threading model
 * - All JNI calls that mutate C++ state are issued exclusively from the game-loop thread
 *   ([run]), so no mutex is required on the C++ side.
 * - Touch events arrive on the main thread and write only to [@Volatile] primitives
 *   ([touchX], [pendingAction]). The game loop consumes them on the next tick.
 * - Brick dimensions (uniform within a level) are cached after each level transition so
 *   [drawBricks] skips the JNI boundary every frame.
 *
 * ## Style notes
 * - `Paint` objects are allocated once at construction; only their mutable properties
 *   (color, textSize, textAlign) are updated at draw time to avoid per-frame allocation.
 * - Font sizes are expressed as fractions of screen *height* so they scale across devices,
 *   but are kept small enough that the longest string ("Level Complete!") never overflows
 *   the screen *width*.
 */
class GameView(context: Context) : SurfaceView(context), SurfaceHolder.Callback, Runnable {

    private external fun nativeInit(w: Int, h: Int)

    private external fun nativeUpdate(dt: Float): Int

    private external fun nativeSetPaddleX(x: Float)

    private external fun nativeGetBallX(): Float

    private external fun nativeGetBallY(): Float

    private external fun nativeGetBallRadius(): Float

    private external fun nativeGetPaddleX(): Float

    private external fun nativeGetPaddleY(): Float

    private external fun nativeGetPaddleW(): Float

    private external fun nativeGetPaddleH(): Float

    private external fun nativeGetScore(): Int

    private external fun nativeGetLives(): Int

    private external fun nativeGetLevel(): Int

    private external fun nativeGetBrickData(): FloatArray

    private external fun nativeGetBrickW(): Float

    private external fun nativeGetBrickH(): Float

    private external fun nativeRestart()

    private external fun nativeNextLevel()

    companion object {

        init { System.loadLibrary("breakout") }

        /** Matches [GamePhase::Playing]  on the C++ side (value 0). */
        const val STATE_PLAYING = 0

        /** Matches [GamePhase::Success]  on the C++ side (value 1). */
        const val STATE_LEVEL_COMPLETE = 1

        /** Matches [GamePhase::GameOver] on the C++ side (value 2). */
        const val STATE_GAME_OVER = 2

        const val ACTION_NONE = 0
        const val ACTION_RETRY = 1
        const val ACTION_EXIT = 2
        const val ACTION_NEXT_LEVEL = 3
    }

    // ── Thread-safe input state ───────────────────────────────────────────────
    // Written by the main thread (touch events), read by the game-loop thread.
    // @Volatile guarantees cross-thread visibility without a lock; this is safe
    // because both fields are written atomically (single primitive assignments).

    /** Latest finger X position. -1 means no touch has occurred yet. */
    @Volatile private var touchX = -1f

    /** Pending UI action (retry / exit / next level). Consumed once per tick. */
    @Volatile private var pendingAction = ACTION_NONE

    // ── Game state (game-loop thread only) ────────────────────────────────────

    private var gameState = STATE_PLAYING
    private var initialized = false
    private var running = false
    private var thread: Thread? = null
    private var lastTime = 0L

    /**
     * Brick width and height are uniform for all bricks in a level.
     * Cached here so [drawBricks] does not cross the JNI boundary on every frame.
     * Refreshed after [nativeInit], [nativeRestart], and [nativeNextLevel].
     */
    private var cachedBrickW = 0f
    private var cachedBrickH = 0f

    private fun cacheBrickDims() {
        cachedBrickW = nativeGetBrickW()
        cachedBrickH = nativeGetBrickH()
    }

    // ── Button hit-test rects ─────────────────────────────────────────────────
    // Written by the game-loop thread (during rendering), read by [onTouchEvent]
    // on the main thread. @Volatile publishes the reference atomically on JVM.

    @Volatile private var retryRect = RectF()
    @Volatile private var exitRect = RectF()
    @Volatile private var continueRect = RectF()

    // ── Paint objects ─────────────────────────────────────────────────────────
    // Allocated once; never recreated. Only mutable properties are changed at runtime.
    // All drawing happens on the game-loop thread, so no synchronization is needed.

    private val bgPaint = Paint().apply {
        color = Color.rgb(15, 15, 35)
    }

    private val ballPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        setShadowLayer(8f, 0f, 0f, Color.argb(180, 100, 200, 255))
    }

    private val paddlePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.rgb(50, 200, 230)
        setShadowLayer(10f, 0f, 0f, Color.argb(160, 50, 200, 230))
    }

    private val brickFillPaint = Paint(Paint.ANTI_ALIAS_FLAG)

    private val brickEdgePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2f
        color = Color.argb(80, 255, 255, 255)
    }

    /**
     * Brick fill color, indexed by **hitsLeft** (not brick type).
     *
     * A 3-hit (red) brick degrades to orange after the first hit, then to blue —
     * no numeric overlay is needed to communicate remaining health.
     *
     * Index 0 is unused: a brick with 0 hits is dead and is never drawn.
     */
    private val hitsColors = intArrayOf(
        0,
        Color.rgb(70, 130, 220),    // 1 hit left  — blue
        Color.rgb(210, 140, 30),    // 2 hits left — orange
        Color.rgb(200, 55, 55),     // 3 hits left — red
    )

    /** Reused for both HUD text and any single-color text. textSize is set per call-site. */
    private val hudPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textSize = 0f
        typeface = Typeface.DEFAULT_BOLD
    }

    private val overlayPaint = Paint().apply {
        color = Color.argb(190, 0, 0, 20)
    }

    private val titlePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textAlign = Paint.Align.CENTER
        typeface = Typeface.DEFAULT_BOLD
    }

    private val subPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.rgb(180, 180, 200)
        textAlign = Paint.Align.CENTER
    }

    private val btnFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.rgb(60, 120, 200)
    }

    private val btnRedPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.rgb(180, 50, 50)
    }

    private val btnTextPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textAlign = Paint.Align.CENTER
        typeface = Typeface.DEFAULT_BOLD
    }

    // ── Lifecycle ─────────────────────────────────────────────────────────────

    init {
        holder.addCallback(this)
        isFocusable = true
        setLayerType(LAYER_TYPE_HARDWARE, null)
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        running = true
        thread = Thread(this).apply {
            name = "GameLoop"
            start()
        }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, w: Int, h: Int) {
        if (!initialized) {
            nativeInit(w, h)
            cacheBrickDims()
            initialized = true
        }
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        running = false
        thread?.join(2000)
    }

    // ── Game loop ─────────────────────────────────────────────────────────────

    /**
     * Game-loop body executed on the dedicated background thread.
     *
     * Each tick:
     * 1. Consume any pending input ([processInput])
     * 2. Advance physics in C++ ([nativeUpdate])
     * 3. Render the current frame
     * 4. Sleep the remainder of the 16 ms budget (~60 fps cap)
     */
    override fun run() {
        lastTime = SystemClock.elapsedRealtime()

        while (running) {
            val now = SystemClock.elapsedRealtime()
            val dt = ((now - lastTime) / 1000f).coerceAtMost(0.05f)
            lastTime = now

            if (initialized) {
                processInput()

                if (gameState == STATE_PLAYING) {
                    gameState = nativeUpdate(dt)
                }
            }

            val canvas = holder.lockCanvas()

            if (canvas != null) {
                try {
                    render(canvas)
                } finally {
                    holder.unlockCanvasAndPost(canvas)
                }
            }

            val elapsed = SystemClock.elapsedRealtime() - now
            val sleepTime = 16L - elapsed

            if (sleepTime > 0) Thread.sleep(sleepTime)
        }
    }

    /**
     * Reads [pendingAction] and [touchX] and dispatches them to the C++ layer.
     * Must only be called from the game-loop thread.
     */
    private fun processInput() {
        val action = pendingAction
        if (action != ACTION_NONE) pendingAction = ACTION_NONE

        when (action) {
            ACTION_RETRY -> {
                nativeRestart()
                cacheBrickDims()
                gameState = STATE_PLAYING
            }
            ACTION_NEXT_LEVEL -> {
                nativeNextLevel()
                cacheBrickDims()
                gameState = STATE_PLAYING
            }
            ACTION_EXIT -> Handler(Looper.getMainLooper()).post {
                (context as? MainActivity)?.finish()
            }
        }

        if (gameState == STATE_PLAYING && touchX >= 0f) {
            nativeSetPaddleX(touchX)
        }
    }

    // ── Rendering ─────────────────────────────────────────────────────────────

    private fun render(canvas: Canvas) {
        if (!initialized) return

        val w = canvas.width.toFloat()
        val h = canvas.height.toFloat()

        canvas.drawRect(0f, 0f, w, h, bgPaint)
        drawBricks(canvas)
        drawPaddle(canvas)
        drawBall(canvas)
        drawHud(canvas, w, h)

        when (gameState) {
            STATE_LEVEL_COMPLETE -> drawLevelComplete(canvas, w, h)
            STATE_GAME_OVER -> drawGameOver(canvas, w, h)
        }
    }

    /**
     * Draws all alive bricks from the C++ SoA brick pool.
     *
     * The data array has stride 4: `[x, y, type, hitsLeft]` per brick.
     * Width and height are uniform and come from [cachedBrickW] / [cachedBrickH]
     * so they are not included in the per-frame payload.
     */
    private fun drawBricks(canvas: Canvas) {
        val data = nativeGetBrickData()
        val count = data.size / 4
        val bw = cachedBrickW
        val bh = cachedBrickH
        val rect = RectF()

        for (i in 0 until count) {
            val o = i * 4
            val hitsLeft = data[o + 3].toInt()

            if (hitsLeft <= 0) continue

            val bx = data[o]
            val by = data[o + 1]
            // data[o + 2] is brick type — unused here; color is driven by hitsLeft alone.

            brickFillPaint.color = hitsColors[hitsLeft.coerceIn(1, 3)]

            rect.set(bx, by, bx + bw, by + bh)
            canvas.drawRoundRect(rect, 6f, 6f, brickFillPaint)
            canvas.drawRoundRect(rect, 6f, 6f, brickEdgePaint)
        }
    }

    private fun drawPaddle(canvas: Canvas) {
        val px = nativeGetPaddleX()
        val py = nativeGetPaddleY()
        val pw = nativeGetPaddleW()
        val ph = nativeGetPaddleH()
        val rect = RectF(px - pw / 2, py - ph / 2, px + pw / 2, py + ph / 2)
        canvas.drawRoundRect(rect, ph / 2, ph / 2, paddlePaint)
    }

    private fun drawBall(canvas: Canvas) {
        canvas.drawCircle(nativeGetBallX(), nativeGetBallY(), nativeGetBallRadius(), ballPaint)
    }

    /**
     * Draws the score / level / lives HUD strip at the top of the screen.
     * Font size is `h * 0.022` — roughly 42 px on a 1920-px-tall screen.
     */
    private fun drawHud(canvas: Canvas, w: Float, h: Float) {
        val sz = h * 0.022f

        hudPaint.textSize = sz
        hudPaint.color = Color.WHITE

        hudPaint.textAlign = Paint.Align.LEFT
        canvas.drawText("Score: ${nativeGetScore()}", sz * 0.5f, sz * 1.3f, hudPaint)

        hudPaint.textAlign = Paint.Align.CENTER
        canvas.drawText("Lv ${nativeGetLevel()}", w * 0.5f, sz * 1.3f, hudPaint)

        hudPaint.textAlign = Paint.Align.RIGHT
        canvas.drawText("♥ ${nativeGetLives()}", w - sz * 0.5f, sz * 1.3f, hudPaint)
    }

    private fun drawLevelComplete(canvas: Canvas, w: Float, h: Float) {
        canvas.drawRect(0f, 0f, w, h, overlayPaint)

        // Title size capped at h * 0.045 so "Level Complete!" (15 chars) fits within
        // the screen width on a standard 1080-px-wide device.
        titlePaint.textSize = h * 0.045f
        canvas.drawText("Level Complete!", w / 2, h * 0.33f, titlePaint)

        subPaint.textSize = h * 0.030f
        canvas.drawText("Score: ${nativeGetScore()}", w / 2, h * 0.43f, subPaint)

        val btnW = w * 0.52f
        val btnH = h * 0.085f
        val r = RectF(w / 2 - btnW / 2, h * 0.55f, w / 2 + btnW / 2, h * 0.55f + btnH)
        continueRect = r

        canvas.drawRoundRect(r, 20f, 20f, btnFillPaint)

        btnTextPaint.textSize = h * 0.028f
        canvas.drawText("Next Level", w / 2, r.centerY() + btnTextPaint.textSize * 0.38f, btnTextPaint)
    }

    private fun drawGameOver(canvas: Canvas, w: Float, h: Float) {
        canvas.drawRect(0f, 0f, w, h, overlayPaint)

        titlePaint.textSize = h * 0.045f
        canvas.drawText("Game Over", w / 2, h * 0.33f, titlePaint)

        subPaint.textSize = h * 0.030f
        canvas.drawText("Score: ${nativeGetScore()}", w / 2, h * 0.43f, subPaint)

        val btnW = w * 0.52f
        val btnH = h * 0.085f
        val gap = h * 0.025f
        val top = h * 0.55f

        val rRetry = RectF(w / 2 - btnW / 2, top, w / 2 + btnW / 2, top + btnH)
        val rExit = RectF(w / 2 - btnW / 2, top + btnH + gap, w / 2 + btnW / 2, top + btnH * 2 + gap)

        retryRect = rRetry
        exitRect = rExit

        canvas.drawRoundRect(rRetry, 20f, 20f, btnFillPaint)
        canvas.drawRoundRect(rExit, 20f, 20f, btnRedPaint)

        btnTextPaint.textSize = h * 0.028f
        val textOff = btnTextPaint.textSize * 0.38f

        canvas.drawText("Retry", w / 2, rRetry.centerY() + textOff, btnTextPaint)
        canvas.drawText("Exit", w / 2, rExit.centerY() + textOff, btnTextPaint)
    }

    // ── Touch input ───────────────────────────────────────────────────────────

    /**
     * Handles touch events on the main thread.
     *
     * - [STATE_PLAYING]: forwards finger X to the paddle via [touchX].
     * - [STATE_LEVEL_COMPLETE] / [STATE_GAME_OVER]: a tap on a button sets
     *   [pendingAction], which [processInput] consumes on the next game-loop tick.
     */
    override fun onTouchEvent(event: MotionEvent): Boolean {
        val x = event.x
        val y = event.y
        val isDown = event.action == MotionEvent.ACTION_DOWN

        when (gameState) {
            STATE_PLAYING -> touchX = x

            STATE_LEVEL_COMPLETE -> if (isDown && continueRect.contains(x, y)) {
                pendingAction = ACTION_NEXT_LEVEL
            }

            STATE_GAME_OVER -> if (isDown) when {
                retryRect.contains(x, y) -> pendingAction = ACTION_RETRY
                exitRect.contains(x, y) -> pendingAction = ACTION_EXIT
            }
        }

        return true
    }
}
