// Spiros Zervos

#include <jni.h>
#include <cmath>
#include <algorithm>
#include <cstdlib>
#include <random>


#pragma region GameConstants

/**
 * @brief   Deterministic number of brick columns.
 */
constexpr int BRICK_COLS = 8;

/**
 * @brief   Deterministic number of brick rows.
 */
constexpr int BRICK_ROWS = 5;

/**
 * @brief   Upper bound of brick amount (= 40). This is the max number of bricks a Level can have.
 */
constexpr int MAX_BRICKS = BRICK_COLS * BRICK_ROWS;

/**
 * @brief   Distance (pixels) between each brick;
 */
constexpr int BRICK_PADDING = 8;

/**
 * @brief   The total padding on the y-axis.
 */
constexpr float TOTAL_PAD = BRICK_PADDING * (BRICK_COLS + 1);

/**
 * @brief   The amount of collisions required to increase the speed.
 */
constexpr uint32_t COLLISION_FREQUENCY = 3;

/**
 * @brief   Caps ball speed to base speed times the multiplier.
 */
constexpr uint32_t SPEED_CAP_MULTIPLIER = 2;

#pragma endregion

#pragma region GameState

/**
 * @brief   Describes the ball used in the breakout game.
 */
struct BreakoutBall
{
    BreakoutBall() : Coord_X{-1}, Coord_Y{-1}, Radius{-1}, Velocity_X{-1}, Velocity_Y{-1}, BaseSpeed{-1}
    {

    }

    /**
     * @brief   Ball's x-coordinate.
     */
    float Coord_X;

    /**
     * @brief   Ball's x-coordinate.
     */
    float Coord_Y;

    /**
     * @brief   Ball's radius.
     */
    float Radius;

    /**
     * @brief   Ball's velocity on x-axis.
     */
    float Velocity_X;

    /**
     * @brief   Ball's velocity on y-axis.
     */
    float Velocity_Y;

    /**
     * @brief   The base speed of the ball.
     */
    float BaseSpeed;
};

/**
 * @brief   Describes the paddle used in the breakout game.
 */
struct BreakoutPaddle
{
    BreakoutPaddle() : Coord_X{-1}, Coord_Y{-1}, Width{-1}, Height{-1}
    {

    }

    float Coord_X;

    float Coord_Y;

    float Width;

    float Height;
};

/**
 * @brief   Describes the phase the game is currently in.
 *          Underlying type is uint32_t so the value maps cleanly to jint in JNI
 *          (values 0–2 are well within the signed 32-bit range).
 */
enum class GamePhase : uint32_t
{
    Playing  = 0,   ///< Ball in play, input active.
    Success  = 1,   ///< All bricks cleared; awaiting next-level input.
    GameOver = 2,   ///< All lives lost; awaiting retry or exit.
    Default  = 3    ///< Pre-init sentinel — set before nativeInit() is called.
};

struct GameState
{
    BreakoutBall Ball{};

    BreakoutPaddle Paddle{};

    GamePhase Phase = GamePhase::Default;

    int Score = -1;

    int Lives = -1;

    uint32_t Level = -1;

    int CollisionCount = -1;
};

/**
 * @brief   Universal game State that holds all the game progress. Mirrors Unreal's UGameState.
 */
static GameState GS;

namespace Screen
{
    static int ScreenWidth = 0;

    static int ScreenHeight = 0;

    /**
     * @brief   Ball ceiling.
     */
    static float TopBoundary = 0.0f;
}

namespace Brick
{
    /**
     * @brief   Shared brick width for the current Level.
     *          Cannot be computed here — Screen::ScreenWidth is 0 at static init time.
     *          Assigned in initBricks() after nativeInit() has set the screen dimensions.
     */
    static float BrickWidth = 0.0f;

    /**
     * @brief   Shared brick height for the current Level.
     */
    static float BrickHeight = 30.0f;
}

namespace BrickPool
{
    static float BrickX [MAX_BRICKS];   // left edge

    static float BrickY [MAX_BRICKS];   // top edge

    static int BrickType[MAX_BRICKS];   // 1=normal  2=hard  3=super

    static int BrickHits[MAX_BRICKS];   // hits remaining (0 == destroyed)

    static int BrickCount = 0;
}

#pragma endregion

#pragma region GameMechanic

/**
 * @brief   Initializes the brick pool.
 */
static void initBricks()
{
    BrickPool::BrickCount = 0;

    // This is the earliest safe point to derive BrickWidth.

    Brick::BrickWidth = (static_cast<float>(Screen::ScreenWidth) - TOTAL_PAD) / static_cast<float>(BRICK_COLS);

    // Deterministic per Level for reproducibility.

    const uint32_t Seed = GS.Level * 23623u;

    std::mt19937 RNG(Seed);

    std::uniform_int_distribution<int> EmptyCellDist(0, 3);

    std::uniform_int_distribution<int> BrickTypeRollDist(0, 9);

    // Brick top row is 14% lowered to steer clear of the HUD.

    int BrickTopY = static_cast<int>((static_cast<float>(Screen::ScreenHeight) * 0.28f));

    // Populate the brick pool.

    for (int Row = 0; Row < BRICK_ROWS; Row++)
    {
        for (int Column = 0; Column < BRICK_COLS; Column++)
        {
            // ~25 % of cells empty

            if (EmptyCellDist(RNG) == 0) continue;

            int i = BrickPool::BrickCount++;

            BrickPool::BrickX[i]  = BRICK_PADDING + static_cast<float>(Column) * (Brick::BrickWidth + BRICK_PADDING);

            BrickPool::BrickY[i]  = static_cast<float>(BrickTopY) + static_cast<float>(Row) * (Brick::BrickHeight + BRICK_PADDING);

            // Set the brick type.

            // 50 / 30 / 20 split
            int r = BrickTypeRollDist(RNG);

            if (r < 5)
            {
                BrickPool::BrickType[i] = 1;

                BrickPool::BrickHits[i] = 1;
            }
            else if (r < 8)
            {
                BrickPool::BrickType[i] = 2;

                BrickPool::BrickHits[i] = 2;
            }
            else
            {
                BrickPool::BrickType[i] = 3;

                BrickPool::BrickHits[i] = 3;
            }
        }
    }

    // Safety net: if randomness left fewer than two full rows, fill completely.

    if (BrickPool::BrickCount < BRICK_COLS * 2)
    {
        BrickPool::BrickCount = 0;

        for (int Row = 0; Row < BRICK_ROWS; Row++)
        {
            for (int Column = 0; Column < BRICK_COLS; Column++)
            {
                int i = BrickPool::BrickCount++;

                BrickPool::BrickX[i]  = BRICK_PADDING + static_cast<float>(Column) * (Brick::BrickWidth + BRICK_PADDING);

                BrickPool::BrickY[i]  = static_cast<float>(BrickTopY) + static_cast<float>(Row) * (Brick::BrickHeight + BRICK_PADDING);

                // 50 / 30 / 20 split
                int r = BrickTypeRollDist(RNG);

                if (r < 5)
                {
                    BrickPool::BrickType[i] = 1;

                    BrickPool::BrickHits[i] = 1;
                }
                else if (r < 8)
                {
                    BrickPool::BrickType[i] = 2;

                    BrickPool::BrickHits[i] = 2;
                }
                else
                {
                    BrickPool::BrickType[i] = 3;

                    BrickPool::BrickHits[i] = 3;
                }
            }
        }
    }
}

/**
 * @brief   Resets the ball to its original position and velocity.
 */
static void resetBall()
{
    GS.Ball.Coord_X = static_cast<float>(Screen::ScreenWidth) * 0.5f;

    GS.Ball.Coord_Y = static_cast<float>(Screen::ScreenHeight) * 0.60f;

    GS.Ball.Radius = static_cast<float>(Screen::ScreenWidth) * 0.025f;

    // Shoot the ball at a 135 angle.

    float angle = static_cast<float>(M_PI) * 0.75f;

    GS.Ball.Velocity_X = GS.Ball.BaseSpeed * cosf(angle);

    GS.Ball.Velocity_Y = -GS.Ball.BaseSpeed * sinf(angle);
}

/**
 * @brief   Returns true if the ball circle overlaps the given axis-aligned rectangle. Uses the
 *          nearest-point-on-rect to circle-centre distance test.
 */
static bool circleHitsRect(float rx, float ry, float rw, float rh)
{
    float cx = std::max(rx, std::min(GS.Ball.Coord_X, rx + rw));

    float cy = std::max(ry, std::min(GS.Ball.Coord_Y, ry + rh));

    float dx = GS.Ball.Coord_X - cx;

    float dy = GS.Ball.Coord_Y - cy;

    return (dx * dx + dy * dy) <= (GS.Ball.Radius * GS.Ball.Radius);
}

/**
 * @brief   Reflects the ball velocity off the given rectangle. Determines the bounce axis by
 *          comparing the minimum horizontal and vertical penetration depths.
 */
static void bounceOffRect(float rx, float ry, float rw, float rh)
{
    float OverlapL = (GS.Ball.Coord_X + GS.Ball.Radius) - rx;

    float OverlapR = (rx + rw) - (GS.Ball.Coord_X - GS.Ball.Radius);

    float OverlapT = (GS.Ball.Coord_Y + GS.Ball.Radius) - ry;

    float OverlapB = (ry + rh) - (GS.Ball.Coord_Y - GS.Ball.Radius);

    if (std::min(OverlapL, OverlapR) < std::min(OverlapT, OverlapB))
    {
        GS.Ball.Velocity_X = -GS.Ball.Velocity_X;
    }
    else
    {
        GS.Ball.Velocity_Y = -GS.Ball.Velocity_Y;
    }
}

#pragma endregion

#pragma region Game

/**
 * @brief   Initializes the Level.
 */
static void initLevel(int level, int lives, int score)
{
    // Ball ceiling is just below the HUD.
    Screen::TopBoundary = static_cast<float>(Screen::ScreenHeight) * 0.09f;

    GS.Level = level;
    GS.Lives = lives;
    GS.Score = score;
    GS.CollisionCount = 0;
    GS.Phase = GamePhase::Playing;
    GS.Ball.BaseSpeed = static_cast<float>(Screen::ScreenHeight) * 0.45f + static_cast<float>(level) * static_cast<float>(Screen::ScreenHeight) * 0.03f;
    GS.Paddle.Width = static_cast<float>(Screen::ScreenWidth) * 0.22f;
    GS.Paddle.Height = static_cast<float>(Screen::ScreenHeight) * 0.018f;
    GS.Paddle.Coord_X = static_cast<float>(Screen::ScreenWidth) * 0.5f;
    GS.Paddle.Coord_Y = static_cast<float>(Screen::ScreenHeight) - static_cast<float>(Screen::ScreenHeight) * 0.10f;

    initBricks();

    resetBall();
}

/**
 * @brief   Advances physics by one time-step and returns the resulting GamePhase.
 *          Returns immediately if the game is not in the Playing phase.
 */
static GamePhase updateGame(float dt)
{
    if (GS.Phase != GamePhase::Playing)
    {
        return GS.Phase;
    }

    GS.Ball.Coord_X += GS.Ball.Velocity_X * dt;
    GS.Ball.Coord_Y += GS.Ball.Velocity_Y * dt;

    // Check for wall bounces.

    if (GS.Ball.Coord_X - GS.Ball.Radius < 0.0f)
    {
        GS.Ball.Coord_X = GS.Ball.Radius;

        GS.Ball.Velocity_X = fabsf(GS.Ball.Velocity_X);
    }

    if (GS.Ball.Coord_X + GS.Ball.Radius > static_cast<float>(Screen::ScreenWidth))
    {
        GS.Ball.Coord_X = static_cast<float>(Screen::ScreenWidth) - GS.Ball.Radius;

        GS.Ball.Velocity_X = -fabsf(GS.Ball.Velocity_X);
    }

    if (GS.Ball.Coord_Y - GS.Ball.Radius < Screen::TopBoundary)
    {
        GS.Ball.Coord_Y = Screen::TopBoundary + GS.Ball.Radius;

        GS.Ball.Velocity_Y = fabsf(GS.Ball.Velocity_Y);
    }

    // Check for life loss.

    if (GS.Ball.Coord_Y - GS.Ball.Radius > static_cast<float>(Screen::ScreenHeight))
    {
        if (--GS.Lives <= 0)
        {
            // Out of lives.

            GS.Phase = GamePhase::GameOver;

            return GamePhase::GameOver;
        }

        resetBall();

        return GamePhase::Playing;
    }

    // Check for collision with paddle.

    float PaddleLeft = GS.Paddle.Coord_X - GS.Paddle.Width * 0.5f;

    float PaddleTop  = GS.Paddle.Coord_Y - GS.Paddle.Height * 0.5f;

    if (GS.Ball.Velocity_Y > 0 && circleHitsRect(PaddleLeft, PaddleTop, GS.Paddle.Width, GS.Paddle.Height))
    {
        float Rel = (GS.Ball.Coord_X - GS.Paddle.Coord_X) / (GS.Paddle.Width * 0.5f);

        float Angle = Rel * static_cast<float>(M_PI) / 3.0f;

        float Spd = sqrtf(GS.Ball.Velocity_X * GS.Ball.Velocity_X + GS.Ball.Velocity_Y * GS.Ball.Velocity_Y);

        GS.Ball.Velocity_X = Spd * sinf(Angle);
        GS.Ball.Velocity_Y = -fabsf(Spd * cosf(Angle));
        // un-stick
        GS.Ball.Coord_Y  = PaddleTop - GS.Ball.Radius - 1.0f;
    }

    // Count alive bricks.

    uint32_t AliveBricks = 0;

    for (int i = 0; i < BrickPool::BrickCount; i++)
    {
        if (BrickPool::BrickHits[i] == 0) continue;

        AliveBricks++;
    }

    // Pass 2 — detect at most one collision per frame.

    for (int i = 0; i < BrickPool::BrickCount; i++)
    {
        if (BrickPool::BrickHits[i] == 0) continue;

        if (circleHitsRect(BrickPool::BrickX[i], BrickPool::BrickY[i], Brick::BrickWidth, Brick::BrickHeight))
        {
            bounceOffRect(BrickPool::BrickX[i], BrickPool::BrickY[i], Brick::BrickWidth, Brick::BrickHeight);

            BrickPool::BrickHits[i]--;

            GS.CollisionCount++;

            if (BrickPool::BrickHits[i] == 0)
            {
                AliveBricks--;

                GS.Score += BrickPool::BrickType[i] * 10;
            }

            // Check if ball should accelerate.

            if (GS.CollisionCount % COLLISION_FREQUENCY == 0)
            {
                float Speed = sqrtf(GS.Ball.Velocity_X * GS.Ball.Velocity_X + GS.Ball.Velocity_Y * GS.Ball.Velocity_Y);

                // SPEED_CAP_MULTIPLIER is uint32_t — explicit cast prevents implicit integral→float promotion warning.
                float SpeedCap = GS.Ball.BaseSpeed * static_cast<float>(SPEED_CAP_MULTIPLIER);

                if (Speed < SpeedCap)
                {
                    // Accelerate ball's speed.

                    float Factor = std::min(1.06f, SpeedCap / Speed);

                    GS.Ball.Velocity_X *= Factor;
                    GS.Ball.Velocity_Y *= Factor;
                }
            }

            break;
        }
    }

    if (AliveBricks == 0)
    {
        // All bricks are broken, end level.

        GS.Phase = GamePhase::Success;

        return GamePhase::Success;
    }

    return GamePhase::Playing;
}

#pragma endregion

#pragma region Exports

extern "C" {

    JNIEXPORT void JNICALL
    Java_com_breakout_game_GameView_nativeInit(JNIEnv*, jobject, jint w, jint h)
    {
        Screen::ScreenWidth = w; Screen::ScreenHeight = h;

        initLevel(1, 3, 0);
    }

    JNIEXPORT jint JNICALL
    Java_com_breakout_game_GameView_nativeUpdate(JNIEnv*, jobject, jfloat dt)
    {
        return static_cast<jint>(updateGame(dt));
    }

    JNIEXPORT void JNICALL
    Java_com_breakout_game_GameView_nativeSetPaddleX(JNIEnv*, jobject, jfloat x)
    {
        float half = GS.Paddle.Width * 0.5f;

        GS.Paddle.Coord_X  = std::max(half, std::min(static_cast<float>(Screen::ScreenWidth) - half, x));
    }

    JNIEXPORT jfloat JNICALL
    Java_com_breakout_game_GameView_nativeGetBallX (JNIEnv*, jobject)
    {
        return GS.Ball.Coord_X;
    }

    JNIEXPORT jfloat JNICALL
    Java_com_breakout_game_GameView_nativeGetBallY (JNIEnv*, jobject)
    {
        return GS.Ball.Coord_Y;
    }

    JNIEXPORT jfloat JNICALL
    Java_com_breakout_game_GameView_nativeGetBallRadius(JNIEnv*, jobject)
    {
        return GS.Ball.Radius;
    }

    // Paddle

    JNIEXPORT jfloat JNICALL
    Java_com_breakout_game_GameView_nativeGetPaddleX(JNIEnv*, jobject)
    {
        return GS.Paddle.Coord_X;
    }

    JNIEXPORT jfloat JNICALL
    Java_com_breakout_game_GameView_nativeGetPaddleY(JNIEnv*, jobject)
    {
        return GS.Paddle.Coord_Y;
    }

    JNIEXPORT jfloat JNICALL
    Java_com_breakout_game_GameView_nativeGetPaddleW(JNIEnv*, jobject)
    {
        return GS.Paddle.Width;
    }

    JNIEXPORT jfloat JNICALL
    Java_com_breakout_game_GameView_nativeGetPaddleH(JNIEnv*, jobject)
    {
        return GS.Paddle.Height;
    }

    // HUD

    JNIEXPORT jint JNICALL
    Java_com_breakout_game_GameView_nativeGetScore(JNIEnv*, jobject)
    {
        return GS.Score;
    }

    JNIEXPORT jint JNICALL
    Java_com_breakout_game_GameView_nativeGetLives(JNIEnv*, jobject)
    {
        return GS.Lives;
    }

    JNIEXPORT jint JNICALL
    Java_com_breakout_game_GameView_nativeGetLevel(JNIEnv*, jobject)
    {
        // GS.Level is uint32_t; explicit cast required to avoid implicit narrowing warning.

        return static_cast<jint>(GS.Level);
    }

    // Brick shared dimensions — queried ONCE per Level change, not per frame

    JNIEXPORT jfloat JNICALL
    Java_com_breakout_game_GameView_nativeGetBrickW(JNIEnv*, jobject)
    {
        return Brick::BrickWidth;
    }

    JNIEXPORT jfloat JNICALL
    Java_com_breakout_game_GameView_nativeGetBrickH(JNIEnv*, jobject)
    {
        return Brick::BrickHeight;
    }

    /**
     * Per-frame brick data: 4 floats per brick — x, y, type, hitsLeft w and h are uniform so they
     * are NOT repeated here (saves 2 floats × 40 bricks).
     */

    JNIEXPORT jfloatArray JNICALL
    Java_com_breakout_game_GameView_nativeGetBrickData(JNIEnv* env, jobject)
    {
        jfloatArray arr = env->NewFloatArray(BrickPool::BrickCount * 4);

        jfloat buf[MAX_BRICKS * 4];

        for (int i = 0; i < BrickPool::BrickCount; i++)
        {
            buf[i * 4 + 0] = BrickPool::BrickX[i];

            buf[i * 4 + 1] = BrickPool::BrickY[i];

            buf[i * 4 + 2] = static_cast<jfloat>(BrickPool::BrickType[i]);

            buf[i * 4 + 3] = static_cast<jfloat>(BrickPool::BrickHits[i]);
        }

        env->SetFloatArrayRegion(arr, 0, BrickPool::BrickCount * 4, buf);

        return arr;
    }

    JNIEXPORT void JNICALL
    Java_com_breakout_game_GameView_nativeRestart(JNIEnv*, jobject)
    {
        initLevel(1, 3, 0);
    }

    JNIEXPORT void JNICALL
    Java_com_breakout_game_GameView_nativeNextLevel(JNIEnv*, jobject)
    {
        initLevel(GS.Level + 1, GS.Lives, GS.Score);
    }

}

#pragma endregion
