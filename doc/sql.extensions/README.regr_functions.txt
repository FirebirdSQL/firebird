---------------------------
Linear Regression Functions
---------------------------

REGR_* functions analyze relationship of the 2 numeric set of data.
These functions calculate with records that both of 2 set are not NULL.

Syntax:

    <regr function> ::= <function name>(<expr1>, <expr2>)
    <function name> := { REGR_AVGX | REGR_AVGY | REGR_COUNT | REGR_INTERCEPT |
                         REGR_R2 | REGR_SLOPE | REGR_SXX | REGR_SXY | REGR_SYY }

Formula use below variable.

Y: <expr1> (<expr1> IS NOT NULL AND <expr2> IS NOT NULL).
X: <expr2> (<expr1> IS NOT NULL AND <expr2> IS NOT NULL).
N: COUNT of recordset except <expr1> IS NULL OR <expr2> IS NULL.

Formula:

    REGR_AVGX(Y, X) = SUM(X) / N
    REGR_AVGY(Y, X) = SUM(Y) / N
    REGR_COUNT(Y, X) = N
    REGR_INTERCEPT(Y, X) = REGR_AVGY(Y, X) - REGR_SLOPE(Y, X) * REGR_AVGX(Y, X)
    REGR_R2(Y, X) = POWER(CORR(Y, X),2)
    REGR_SLOPE(Y, X) = COVAR_POP(Y, X) / VAR_POP(X)
    REGR_SXX(Y, X) = N * VAR_POP(X)
    REGR_SXY(Y, X) = N * COVAR_POP(Y, X)
    REGR_SYY(Y, X) = N * VAR_POP(Y)

Author:

    Hajime Nakagami <nakagami@gmail.com>

Note:

    Functions return NULL if N = 0, except of REGR_COUNT() that returns 0.

    NULL is also returned when the result is not defined, that is:

    - N = 1, for REGR_SLOPE(), REGR_INTERCEPT() and REGR_R2(), as the slope of a
      single point is undefined;
    - VAR_POP(X) = 0 (all values of X are the same), for the same functions.

    The other degenerate results are defined and returned as is:

    - REGR_SXX() and REGR_SXY() are 0 when X is constant;
    - REGR_SXY() and REGR_SYY() are 0 when Y is constant;
    - REGR_SLOPE() is 0 and REGR_INTERCEPT() is REGR_AVGY() when Y is constant;
    - REGR_R2() is 1 when VAR_POP(Y) = 0 and VAR_POP(X) is not zero: the fitted
      line goes through every point, and this is the value defined by the SQL
      standard for that case. The formula above (POWER(CORR(Y, X), 2)) is not
      applicable here, because CORR() returns NULL when any of the variances
      is 0.

    A degenerate set of values never raises an exception. This is also true for
    DECFLOAT arguments, whatever is the current SET DECFLOAT TRAPS setting.
