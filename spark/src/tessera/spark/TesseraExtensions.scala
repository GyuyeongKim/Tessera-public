package tessera.spark

import java.io.ByteArrayOutputStream

import scala.collection.mutable.{ArrayBuffer, ArrayBuilder}

import org.apache.spark.rdd.RDD
import org.apache.spark.sql.SparkSessionExtensions
import org.apache.spark.sql.catalyst.InternalRow
import org.apache.spark.sql.catalyst.expressions._
import org.apache.spark.sql.catalyst.expressions.aggregate.{AggregateExpression, AggregateFunction, Average, Complete, Corr, Count,
  CovPopulation, CovSample, First, Max, Min, StddevPop, StddevSamp, Sum, VariancePop, VarianceSamp}
import org.apache.spark.sql.catalyst.plans.{Inner, LeftOuter, RightOuter}
import org.apache.spark.sql.catalyst.plans.logical.{Aggregate, Expand, Filter, Join, JoinHint, Limit, LimitAndOffset,
  LogicalPlan, OffsetAndLimit, Project, ReturnAnswer, Sort, Window, WindowGroupLimit}
import org.apache.spark.sql.catalyst.rules.Rule
import org.apache.spark.sql.execution.{BinaryExecNode, FilterExec, ProjectExec, SparkPlan, SparkStrategy,
  TakeOrderedAndProjectExec, UnaryExecNode}
import org.apache.spark.sql.execution.adaptive.LogicalQueryStage
import org.apache.spark.sql.execution.window.WindowExec
import org.apache.spark.sql.internal.SQLConf
import org.apache.spark.sql.types._
import org.apache.spark.unsafe.types.UTF8String

object TesseraConf {
  private val LocalN = "local\\[(\\*|\\d+)(?:,\\d+)?\\]".r
  def threads(c: SQLConf): Int = {
    val t = c.getConfString("spark.tessera.threads", "0").toInt
    if (t > 0) t
    else {
      val sc = org.apache.spark.SparkContext.getOrCreate()
      sc.master match {
        case "local" => 1
        case LocalN(n) => if (n == "*") Runtime.getRuntime.availableProcessors else n.toInt
        case _ => sc.getConf.getInt("spark.driver.cores", 1)
      }
    }
  }
}

object TesseraLimit {
  private def side(p: LogicalPlan, k: Attribute): Option[(Double, Double)] = {
    val st = p.stats
    for (n <- st.rowCount if n > 0; cs <- st.attributeStats.get(k); d <- cs.distinctCount if d > 0)
      yield (n.toDouble, d.toDouble)
  }

  def expansion(a: LogicalPlan, ka: Attribute, b: Option[(LogicalPlan, Attribute)]): Double =
    (side(a, ka), b.map { case (p, k) => side(p, k) }) match {
      case (Some((na, da)), None) => na / da
      case (Some((na, da)), Some(Some((nb, db)))) => na * nb / (math.max(da, db) * (na + nb))
      case _ => -1
    }

  def run(a: LogicalPlan, ka: Attribute, b: Option[(LogicalPlan, Attribute)], quiet: Boolean = false): Boolean = {
    val c = SQLConf.get
    val theta = c.getConfString(if (b.isDefined) "spark.tessera.minExpansionCross" else "spark.tessera.minExpansion",
      "0").toDouble
    val verbose = !quiet && c.getConfString("spark.tessera.verbose", "false").toBoolean
    if (theta <= 0 && !verbose) return true
    val e = expansion(a, ka, b)
    val ok = theta <= 0 || e < 0 || e >= theta
    if (verbose) {
      System.err.println(f"tessera: $e%.3g joined rows per input row (estimate), limit $theta%.3g: " +
        (if (ok) "Tessera" else "Spark's plan"))
    }
    ok
  }
}

object TesseraJoinOrder extends Rule[LogicalPlan] with PredicateHelper {
  private val MaxRelations = 8

  def apply(plan: LogicalPlan): LogicalPlan =
    if (!SQLConf.get.getConfString("spark.tessera.joinOrder", "true").toBoolean) plan
    else plan.transformDown { case a: Aggregate => rotated(a).getOrElse(a) }

  private def safe(e: Expression): Boolean = e match {
    case And(l, r) => safe(l) && safe(r)
    case Or(l, r) => safe(l) && safe(r)
    case Not(c) => safe(c)
    case IsNull(c) => TesseraCross.safeGroup(c)
    case IsNotNull(c) => TesseraCross.safeGroup(c)
    case b: BinaryComparison => TesseraCross.safeGroup(b.left) && TesseraCross.safeGroup(b.right)
    case _ => false
  }

  private def joinUnder(p: LogicalPlan): Option[Join] = p match {
    case j: Join => Some(j)
    case Project(list, c) if list.forall(_.isInstanceOf[AttributeReference]) => joinUnder(c)
    case _ => None
  }

  private def flat(j: Join): Option[(Seq[LogicalPlan], Seq[Expression])] = j match {
    case Join(l, r, Inner, cond, JoinHint.NONE) =>
      val (ls, lc) = inputs(l)
      val (rs, rc) = inputs(r)
      Some((ls ++ rs, lc ++ rc ++ cond.toSeq.flatMap(splitConjunctivePredicates)))
    case _ => None
  }
  private def inputs(p: LogicalPlan): (Seq[LogicalPlan], Seq[Expression]) =
    joinUnder(p).flatMap(flat).getOrElse((Seq(p), Nil))

  private def rotated(a: Aggregate): Option[Aggregate] = {
    def top(p: LogicalPlan): Option[Join] = p match {
      case j: Join => Some(j)
      case Project(_, c) => top(c)
      case _ => None
    }
    val j = top(a.child) match {
      case Some(x) => x
      case None => return None
    }
    val (rels, conds) = flat(j) match {
      case Some(x) => x
      case None => return None
    }
    val n = rels.size
    if (n < 3 || n > MaxRelations || !conds.forall(c => c.deterministic && safe(c))) return None
    val refs = conds.map(c => (0 until n).filter(i => c.references.exists(at => rels(i).outputSet.contains(at))).toSet)
    val columns = AttributeSet(rels.flatMap(_.output))
    if (refs.exists(_.size < 2) || !conds.forall(_.references.subsetOf(columns))) return None
    def order(s: Set[Int]): Option[Seq[Int]] = {
      var have = Seq(s.min)
      var grows = true
      while (grows && have.size < s.size) {
        val next = s.toSeq.sorted.find(i => !have.contains(i) && refs.exists(r => r(i) && r.subsetOf(have.toSet + i)))
        grows = next.isDefined
        have = have ++ next
      }
      if (have.size == s.size) Some(have) else None
    }
    def tree(o: Seq[Int]): LogicalPlan = {
      var have = Set(o.head)
      var used = Set.empty[Int]
      o.tail.foldLeft(rels(o.head)) { (p, i) =>
        have += i
        val cs = conds.indices.filter(c => !used(c) && refs(c).subsetOf(have))
        used ++= cs
        Join(p, rels(i), Inner, cs.map(conds).reduceOption((x, y) => And(x, y)), JoinHint.NONE)
      }
    }
    val everyone = (0 until n).toSet
    val written = (0 until inputs(j.left)._1.size).toSet
    val splits = (0 until (1 << (n - 1)) - 1).flatMap { m =>
      val s = everyone.filter(i => i == 0 || ((m >> (i - 1)) & 1) == 1)
      val t = everyone -- s
      val cross = conds.indices.filter(c => !refs(c).subsetOf(s) && !refs(c).subsetOf(t))
      for (os <- order(s); ot <- order(t) if cross.nonEmpty) yield (s, tree(os), tree(ot), cross)
    }
    val byRows = splits.forall { case (_, l, r, _) => l.stats.rowCount.isDefined && r.stats.rowCount.isDefined }
    def size(p: LogicalPlan): BigInt = if (byRows) p.stats.rowCount.get else p.stats.sizeInBytes
    val ranked = splits.map { case (s, l, r, cross) => (size(l) + size(r), if (s == written) 0 else 1, s, l, r, cross) }
      .sortBy(x => (x._1, x._2))
    ranked.iterator.map { case (_, _, s, l, r, cross) =>
      if (s == written) (s, a)
      else {
        val pair = Join(l, r, Inner, Some(cross.map(conds).reduce((x, y) => And(x, y))), JoinHint.NONE)
        (s, a.copy(child = a.child.transformDown { case x if x eq j => Project(j.output, pair) }))
      }
    }.find { case (_, cand) => TesseraStrategy.takes(cand) }.flatMap {
      case (s, cand) => if (s == written) None else Some(cand)
    }
  }
}

class TesseraExtensions extends (SparkSessionExtensions => Unit) {
  override def apply(e: SparkSessionExtensions): Unit = {
    e.injectPlannerStrategy(_ => TesseraStrategy)
    e.injectPreCBORule(_ => TesseraJoinOrder)
  }
}

case class TesseraSpec(kinds: Seq[Int], kIdx: Int, xIdx: Int, vIdx: Int, kType: DataType, xType: DataType,
                       vType: DataType, aggType: DataType, mode: Int, col0Smaller: Boolean, simMeasure: Int = 0,
                       minSim: Double = 0.0, vInt: Boolean = false, ansi: Boolean = true, distinctKeys: Boolean = false,
                       minValue: Long = 0L, topk: Long = -1L, groupTopk: Long = -1L, groupOf: Int = 0)

case class TesseraRankTop(limit: Long, partition: Set[ExprId])

object TesseraStrategy extends SparkStrategy with PredicateHelper {
  private lazy val cpuOk = TesseraNative.supported()

  private def on: Boolean = cpuOk && SQLConf.get.getConfString("spark.tessera.enabled", "true").toBoolean

  def takes(a: Aggregate): Boolean = on && (matchAgg(a) match {
    case Some((spec, left)) => TesseraLimit.run(left, left.output(spec.kIdx), None, quiet = true)
    case None => TesseraCross.matchCross(a).orElse(TesseraCross.matchCross(a, nullOk = true)).exists {
      case (spec, xp, yp, _, _, _) =>
        TesseraLimit.run(xp, xp.output(spec.kx.head), Some((yp, yp.output(spec.ky.head))), quiet = true)
    }
  })

  override def apply(plan: LogicalPlan): Seq[SparkPlan] = plan match {
    case n: TesseraSimNode =>
      if (!cpuOk) throw new UnsupportedOperationException("tessera: this CPU lacks x86-64-v3 (AVX2, BMI2, FMA), which Tessera needs")
      Seq(TesseraExec(n.output, n.spec, planLater(n.child)))
    case _ if !on => Nil
    case ReturnAnswer(root) => topK(root).toSeq
    case Filter(cond, a: Aggregate) => tesseraOf(a).map { case (_, build) => FilterExec(cond, build(Some(cond), -1L, None)) }.toSeq
    case Filter(cond, w: Window) => rankTop(cond, w).toSeq
    case a: Aggregate => tesseraOf(a).map { case (_, build) => build(None, -1L, None) }.toSeq
    case other => topK(other).toSeq
  }

  private def rankTop(cond: Expression, w: Window): Option[SparkPlan] = {
    val a = w.child match {
      case WindowGroupLimit(_, _, _, _, c: Aggregate) => c
      case c: Aggregate => c
      case _ => return None
    }
    val rank = w.windowExpressions match {
      case Seq(al @ Alias(WindowExpression(_: RowNumber | _: Rank, _), _)) => al.exprId
      case _ => return None
    }
    def isRank(e: Expression) = e match {
      case at: Attribute => at.exprId == rank
      case _ => false
    }
    val limits = splitConjunctivePredicates(cond).collect {
      case LessThanOrEqual(r, IntegerLiteral(k)) if isRank(r) => k.toLong
      case LessThan(r, IntegerLiteral(k)) if isRank(r) => k.toLong - 1
      case EqualTo(r, IntegerLiteral(1)) if isRank(r) => 1L
      case GreaterThanOrEqual(IntegerLiteral(k), r) if isRank(r) => k.toLong
      case GreaterThan(IntegerLiteral(k), r) if isRank(r) => k.toLong - 1
    }.filter(_ >= 1)
    val partition = w.partitionSpec.collect { case at: Attribute => at.exprId }.toSet
    if (limits.isEmpty || !plainCond(cond) || partition.isEmpty || partition.size != w.partitionSpec.size || w.orderSpec.isEmpty ||
        w.orderSpec.head.direction != Descending) {
      return None
    }
    tesseraOf(a).flatMap { case (cols, build) =>
      w.orderSpec.head.child match {
        case at: Attribute if cols(at.exprId) =>
          val plan = build(None, -1L, Some(TesseraRankTop(limits.min, partition)))
          Some(FilterExec(cond, WindowExec(w.windowExpressions, w.partitionSpec, w.orderSpec, plan)))
        case _ => None
      }
    }
  }

  private def undistinct(a: Aggregate): Aggregate = a.child match {
    case Aggregate(innerGroups, innerAggs, Expand(projections, eout, child), _) =>
      val g = a.groupingExpressions.size
      val d = innerGroups.size - g - 1
      val attrs = innerGroups.collect { case at: Attribute => at }
      if (d < 2 || attrs.size != innerGroups.size || eout.size < g + d + 1 || projections.exists(_.size != eout.size) ||
          !a.groupingExpressions.zip(attrs).forall { case (ge: Attribute, at) => ge.exprId == at.exprId; case _ => false } ||
          !attrs.zip(eout).forall { case (at, o) => at.exprId == o.exprId }) return a
      val gid = attrs.last
      def isNull(e: Expression) = e match { case Literal(null, _) => true; case _ => false }
      val byId = projections.flatMap { p => p(g + d) match { case IntegerLiteral(i) => Some(i -> p); case _ => None } }.toMap
      if (byId.size != projections.size || byId.exists { case (i, p) => i > 0 && !p.drop(g + d + 1).forall(isNull) } ||
          byId.get(0).exists(_.drop(g + d + 1).exists(_.foldable))) return a
      val pos = eout.map(_.exprId).zipWithIndex.toMap
      val groups = projections.head.take(g)
      var ok = true
      def gidIs(f: Option[Expression]) = f match {
        case Some(EqualTo(at: Attribute, IntegerLiteral(i))) if at.exprId == gid.exprId => Some(i)
        case _ => None
      }
      def column(i: Int, lo: Int, hi: Int)(c: Expression): Expression = c match {
        case at: Attribute if pos.get(at.exprId).exists(k => k >= lo && k < hi) && byId.contains(i) &&
            !isNull(byId(i)(pos(at.exprId))) => byId(i)(pos(at.exprId))
        case l: Literal if i == 0 => l
        case _ => ok = false; c
      }
      def regular(op: Attribute): Expression = innerAggs.collectFirst {
        case al @ Alias(ae: AggregateExpression, _) if al.exprId == op.exprId => ae
      } match {
        case Some(ae) if !ae.isDistinct && ae.filter.isEmpty =>
          ae.copy(aggregateFunction = ae.aggregateFunction.withNewChildren(
            ae.aggregateFunction.children.map(column(0, g + d + 1, eout.size))).asInstanceOf[AggregateFunction])
        case _ => ok = false; op
      }
      val aggs = a.aggregateExpressions.map(_.transformDown {
        case Coalesce(Seq(AggregateExpression(First(op: Attribute, true), _, false, f, _), _: Literal)) if gidIs(f).contains(0) =>
          regular(op)
        case AggregateExpression(First(op: Attribute, true), _, false, f, _) if gidIs(f).contains(0) => regular(op)
        case ae @ AggregateExpression(af, _, false, f, _) if gidIs(f).exists(_ > 0) =>
          ae.copy(aggregateFunction = af.withNewChildren(af.children.map(column(gidIs(f).get, g, g + d)))
            .asInstanceOf[AggregateFunction], isDistinct = true, filter = None)
        case ae: AggregateExpression => ok = false; ae
        case at: Attribute if pos.get(at.exprId).exists(_ < g) => groups(pos(at.exprId))
        case at: Attribute if pos.contains(at.exprId) || at.exprId == gid.exprId => ok = false; at
      } match {
        case n: NamedExpression => n
        case _ => return a
      })
      val r = a.copy(groupingExpressions = groups, aggregateExpressions = aggs, child = child)
      if (ok && r.resolved && r.output.map(o => (o.exprId, o.dataType)) == a.output.map(o => (o.exprId, o.dataType))) r else a
    case _ => a
  }

  private def tesseraOf(a0: Aggregate): Option[(Set[ExprId], (Option[Expression], Long, Option[TesseraRankTop]) => SparkPlan)] = {
    val a = undistinct(a0)
    def outputKinds(partition: Set[ExprId]) = a.output.zipWithIndex.collect { case (at, i) if partition(at.exprId) => i }
    def aggCols(agg: Seq[Boolean]) = agg.zip(a.output).collect { case (true, at) => at.exprId }.toSet
    matchAgg(a) match {
      case Some((spec, left)) =>
        if (!TesseraLimit.run(left, left.output(spec.kIdx), None)) None
        else {
          val cols = aggCols(spec.kinds.map(_ == 2))
          val prune = !(spec.vInt && !spec.ansi)
          def groupOf(r: TesseraRankTop): Option[(Long, Int)] = outputKinds(r.partition).map(spec.kinds) match {
            case Seq(s) if s < 2 && prune =>
              Some((r.limit, if (spec.mode == 0 || spec.mode == 3) 0 else if ((s == 0) == spec.col0Smaller) 1 else 2))
            case _ => None
          }
          Some((cols, (having: Option[Expression], topk: Long, rank: Option[TesseraRankTop]) => {
            val g = rank.flatMap(groupOf)
            TesseraExec(a.output, spec.copy(minValue = if (prune) minValue(having, cols) else 0L,
              topk = if (prune) topk else -1L, groupTopk = g.map(_._1).getOrElse(-1L), groupOf = g.map(_._2).getOrElse(0)),
              planLater(left))
          }))
        }
      case None =>
        TesseraCross.matchCross(a).orElse(TesseraCross.matchCross(a, nullOk = true)).filter { case (spec, xp, yp, _, _, _) =>
          TesseraLimit.run(xp, xp.output(spec.kx.head), Some((yp, yp.output(spec.ky.head))))
        }.map { case (spec, xp, yp, proj, xb, yb) =>
          def input(p: LogicalPlan, base: LogicalPlan): SparkPlan = p match {
            case Project(list, _) if !(p eq base) => ProjectExec(list, planLater(base))
            case _ => planLater(base)
          }
          val cols = if (proj.isDefined) Set.empty[ExprId] else aggCols(spec.kinds.map(_._1 == 2))
          val prune = (spec.two || !(spec.vInt && !spec.ansi)) && !spec.scalar
          def groupOf(r: TesseraRankTop): Option[(Long, Int)] = {
            val parts = outputKinds(r.partition).map(spec.kinds)
            val side = parts.headOption.map(_._1).getOrElse(-1)
            val whole = side >= 0 && side < 2 && parts.forall(_._1 == side) &&
              parts.size == (if (side == 0) spec.xIdx.size else spec.yIdx.size)
            if (whole && prune && !spec.two && spec.filters.isEmpty && proj.isEmpty && !spec.kinds.exists(_._1 > 2)) {
              Some((r.limit, if (spec.symmetric) 0 else if (side == 0) 3 else 4))
            } else None
          }
          (cols, (having: Option[Expression], topk: Long, rank: Option[TesseraRankTop]) => {
            val g = rank.flatMap(groupOf)
            val exec = TesseraCrossExec(proj.map(_._1).getOrElse(a.output), spec.copy(
              minValue = if (prune) minValue(having, cols) else 0L,
              topk = if (prune && spec.filters.isEmpty && proj.isEmpty) topk else -1L,
              groupTopk = g.map(_._1).getOrElse(-1L), groupOf = g.map(_._2).getOrElse(0)), input(xp, xb), input(yp, yb))
            proj.map { case (_, list) => ProjectExec(list, exec) }.getOrElse(exec)
          })
        }
    }
  }

  private def plainCond(e: Expression): Boolean = e match {
    case And(l, r) => plainCond(l) && plainCond(r)
    case Or(l, r) => plainCond(l) && plainCond(r)
    case Not(c) => plainCond(c)
    case IsNull(_: Attribute) | IsNotNull(_: Attribute) => true
    case b: BinaryComparison =>
      def plain(o: Expression) = o.isInstanceOf[Attribute] || o.isInstanceOf[Literal]
      plain(b.left) && plain(b.right)
    case _ => false
  }

  private def minValue(cond: Option[Expression], cols: Set[ExprId]): Long = {
    if (!cond.forall(plainCond)) return 0L
    def boundOf(l: Literal): Long = {
      val d = l.value match {
        case n: java.lang.Number => n.doubleValue
        case d: Decimal => d.toDouble
        case _ => 0.0
      }
      if (d >= 1 && d < 9007199254740992.0) math.floor(d).toLong else 0L
    }
    cond.toSeq.flatMap(splitConjunctivePredicates).map {
      case GreaterThanOrEqual(a: Attribute, l: Literal) if cols(a.exprId) => boundOf(l)
      case GreaterThan(a: Attribute, l: Literal) if cols(a.exprId) => boundOf(l)
      case LessThanOrEqual(l: Literal, a: Attribute) if cols(a.exprId) => boundOf(l)
      case LessThan(l: Literal, a: Attribute) if cols(a.exprId) => boundOf(l)
      case _ => 0L
    }.foldLeft(0L)(math.max)
  }

  private def lowerBoundsOn(cond: Option[Expression], at: ExprId): Boolean =
    cond.toSeq.flatMap(splitConjunctivePredicates).forall {
      case GreaterThanOrEqual(a: Attribute, _: Literal) => a.exprId == at
      case GreaterThan(a: Attribute, _: Literal) => a.exprId == at
      case LessThanOrEqual(_: Literal, a: Attribute) => a.exprId == at
      case LessThan(_: Literal, a: Attribute) => a.exprId == at
      case _ => false
    }

  private def topK(p: LogicalPlan): Option[SparkPlan] = {
    val thr = SQLConf.get.topKSortFallbackThreshold
    def take(limit: Int, offset: Int, order: Seq[SortOrder], projectList: Option[Seq[NamedExpression]],
             child: LogicalPlan): Option[SparkPlan] = {
      val (having, a) = child match {
        case Filter(c, a: Aggregate) => (Some(c), a)
        case a: Aggregate => (None, a)
        case _ => return None
      }
      tesseraOf(a).flatMap { case (cols, build) =>
        val ordered = order.headOption.filter(_.direction == Descending).map(_.child).collect {
          case at: Attribute if cols(at.exprId) => at.exprId
        }
        if (ordered.isEmpty) None
        else {
          val t = build(having, if (lowerBoundsOn(having, ordered.get)) limit.toLong else -1L, None)
          Some(TakeOrderedAndProjectExec(limit, order, projectList.getOrElse(child.output),
            having.map(FilterExec(_, t)).getOrElse(t), offset))
        }
      }
    }
    p match {
      case LimitAndOffset(limit, offset, Sort(order, true, child, _)) if limit < thr =>
        take(limit, offset, order, None, child)
      case LimitAndOffset(limit, offset, Project(pl, Sort(order, true, child, _))) if limit < thr =>
        take(limit, offset, order, Some(pl), child)
      case OffsetAndLimit(offset, limit, Sort(order, true, child, _)) if offset + limit < thr =>
        take(offset + limit, offset, order, None, child)
      case OffsetAndLimit(offset, limit, Project(pl, Sort(order, true, child, _))) if offset + limit < thr =>
        take(offset + limit, offset, order, Some(pl), child)
      case Limit(IntegerLiteral(limit), Sort(order, true, child, _)) if limit < thr =>
        take(limit, 0, order, None, child)
      case Limit(IntegerLiteral(limit), Project(pl, Sort(order, true, child, _))) if limit < thr =>
        take(limit, 0, order, Some(pl), child)
      case _ => None
    }
  }

  private def isInt(t: DataType): Boolean = t == IntegerType || t == LongType || t == ShortType

  def unstage(p: LogicalPlan): LogicalPlan = p.transformDown { case s: LogicalQueryStage => unstage(s.logicalPlan) }
  def sameInput(l: LogicalPlan, r: LogicalPlan): Boolean = unstage(l).sameResult(unstage(r))

  private def isKey(t: DataType): Boolean = isInt(t) || t == StringType || TesseraCross.isTemporal(t)

  private def pos(e: Expression, l: LogicalPlan, r: LogicalPlan): Option[(Int, Int)] = e match {
    case a: AttributeReference =>
      val i = l.output.indexWhere(_.exprId == a.exprId)
      val j = r.output.indexWhere(_.exprId == a.exprId)
      if (i >= 0) Some((i, 0)) else if (j >= 0) Some((j, 1)) else None
    case _ => None
  }

  private def pair(a: Expression, b: Expression, l: LogicalPlan, r: LogicalPlan): Option[(Int, Int)] =
    (pos(a, l, r), pos(b, l, r)) match {
      case (Some((i, s)), Some((j, t))) if i == j && s != t => Some((i, s))
      case _ => None
    }

  def through(p: LogicalPlan, names: Map[ExprId, Attribute] = Map.empty): (LogicalPlan, Map[ExprId, Attribute]) = p match {
    case Project(list, c) if list.forall {
          case _: AttributeReference => true
          case Alias(_: AttributeReference, _) => true
          case _ => false
        } =>
      val inner = list.collect { case a @ Alias(r: AttributeReference, _) => a.exprId -> r.toAttribute }.toMap
      through(c, names.map { case (k, v) => k -> inner.getOrElse(v.exprId, v) } ++ inner)
    case other => (other, names)
  }
  def unname(e: Expression, names: Map[ExprId, Attribute]): Expression =
    if (names.isEmpty) e else e.transform { case a: AttributeReference if names.contains(a.exprId) => names(a.exprId) }

  def countsAll(e: Expression, l: LogicalPlan, r: LogicalPlan): Boolean = e match {
    case c if c.foldable => c.eval() != null
    case a: AttributeReference =>
      Seq(l, r).exists(p => p.output.exists(o => o.exprId == a.exprId && (!o.nullable || p.constraints.exists {
        case IsNotNull(b: Attribute) => b.exprId == a.exprId
        case _ => false
      })))
    case _ => false
  }

  private def matchAgg(agg: Aggregate): Option[(TesseraSpec, LogicalPlan)] = through(agg.child) match {
    case (j: Join, names) if j.joinType == Inner && j.condition.isDefined && sameInput(j.left, j.right) =>
      val (l, r) = (j.left, j.right)
      if (agg.groupingExpressions.size != 2) return None
      val g0 = pos(unname(agg.groupingExpressions(0), names), l, r)
      val g1 = pos(unname(agg.groupingExpressions(1), names), l, r)
      if (g0.isEmpty || g1.isEmpty || g0.get._1 != g1.get._1 || g0.get._2 == g1.get._2) return None
      val xIdx = g0.get._1
      var kIdx = -1
      var mode = 0
      var col0Smaller = true
      for (c <- splitConjunctivePredicates(j.condition.get)) {
        c match {
          case EqualTo(a, b) if kIdx < 0 && pair(a, b, l, r).exists(_._1 != xIdx) => kIdx = pair(a, b, l, r).get._1
          case LessThan(a, b) if mode == 0 && pair(a, b, l, r).exists(_._1 == xIdx) =>
            mode = 1; col0Smaller = pair(a, b, l, r).get._2 == 0
          case LessThanOrEqual(a, b) if mode == 0 && pair(a, b, l, r).exists(_._1 == xIdx) =>
            mode = 2; col0Smaller = pair(a, b, l, r).get._2 == 0
          case GreaterThan(a, b) if mode == 0 && pair(a, b, l, r).exists(_._1 == xIdx) =>
            mode = 1; col0Smaller = pair(a, b, l, r).get._2 == 1
          case GreaterThanOrEqual(a, b) if mode == 0 && pair(a, b, l, r).exists(_._1 == xIdx) =>
            mode = 2; col0Smaller = pair(a, b, l, r).get._2 == 1
          case Not(EqualTo(a, b)) if mode == 0 && pair(a, b, l, r).exists(_._1 == xIdx) => mode = 3
          case _ => return None
        }
      }
      if (kIdx < 0) return None
      val xAttr = l.output(xIdx)
      if (!isKey(xAttr.dataType) || !isKey(l.output(kIdx).dataType)) return None
      if (xAttr.nullable && !l.constraints.exists {
            case IsNotNull(a: Attribute) => a.exprId == xAttr.exprId
            case _ => false
          }) return None
      var vIdx = -1
      var aggType: DataType = LongType
      var vInt = false
      var ansi = true
      var distinct = false
      var first: Option[Expression] = None
      val kinds = ArrayBuffer[Int]()
      for (e <- agg.aggregateExpressions) {
        val inner = unname(e match { case Alias(c, _) => c; case other => other }, names)
        pos(inner, l, r) match {
          case Some((i, s)) if i == xIdx => kinds += s
          case Some(_) => return None
          case None =>
            inner match {
              case ae: AggregateExpression if first.exists(_.semanticEquals(ae)) => kinds += 2
              case AggregateExpression(c: Count, Complete, true, None, _) if first.isEmpty && c.children.size == 1 &&
                  pos(c.children.head, l, r).exists(_._1 == kIdx) =>
                distinct = true
                first = Some(inner)
                kinds += 2
              case AggregateExpression(f, Complete, false, None, _) if first.isEmpty =>
                f match {
                  case c: Count if c.children.size == 1 && countsAll(c.children.head, l, r) => aggType = LongType
                  case s: Sum =>
                    s.child match {
                      case m: Multiply =>
                        pair(m.left, m.right, l, r) match {
                          case Some((i, _)) if i != kIdx =>
                            val vt = l.output(i).dataType
                            if (!(isInt(vt) || vt == DoubleType)) return None
                            if (!TesseraEvalModes.ok(s, m, isInt(vt), vt == LongType, vt == ShortType)) return None
                            vInt = isInt(vt)
                            ansi = m.evalContext.evalMode == EvalMode.ANSI
                            if (l.output(i).nullable && !l.constraints.exists {
                                  case IsNotNull(a: Attribute) => a.exprId == l.output(i).exprId
                                  case _ => false
                                }) return None
                            vIdx = i
                            aggType = s.dataType
                          case _ => return None
                        }
                      case _ => return None
                    }
                  case _ => return None
                }
                first = Some(inner)
                kinds += 2
              case _ => return None
            }
        }
      }
      if (aggType != LongType && aggType != DoubleType) return None
      val spec = TesseraSpec(kinds.toSeq, kIdx, xIdx, vIdx, l.output(kIdx).dataType, xAttr.dataType,
        if (vIdx >= 0) l.output(vIdx).dataType else NullType, aggType, mode, col0Smaller, vInt = vIdx >= 0 && vInt,
        ansi = ansi, distinctKeys = distinct)
      Some((spec, l))
    case _ => None
  }
}

case class TesseraPart(n: Int, k: Array[Long], kBytes: Array[Byte], kOffs: Array[Int], x: Array[Long],
                       xBytes: Array[Byte], xOffs: Array[Int], v: Array[Double], iv: Array[Long] = null,
                       many: Array[Double] = null, manyNulls: Array[Long] = null, manyI: Array[Long] = null,
                       nullKeys: Array[Int] = null, f: Array[Long] = null,
                       text: Array[(Array[Byte], Array[Int])] = null, errRow: InternalRow = null)

object TesseraPairFilter {
  def cols(v: Long, dict: Boolean, b: Array[Byte], o: Array[Long], t: Seq[DataType], nulls: Seq[Boolean]): Array[Any] =
    if (!dict) Array[Any](v)
    else if (t.size == 1 && !nulls.contains(true))
      Array[Any](TesseraCross.valueOf(b, o(v.toInt).toInt, (o(v.toInt + 1) - o(v.toInt)).toInt, t.head))
    else TesseraTuple.decode(b, o(v.toInt).toInt, o(v.toInt + 1).toInt, t, nulls)
  def pass(a: Any, b: Any, op: Int): Boolean = if (a == null || b == null) op == 5 && (a == null) != (b == null) else {
    val c = (a, b) match {
      case (x: Long, y: Long) => java.lang.Long.compare(x, y)
      case (x: UTF8String, y: UTF8String) => x.binaryCompare(y)
      case (x, y) => if (x == y) 0 else 1
    }
    op match { case 0 => c < 0; case 1 => c <= 0; case 2 => c > 0; case 3 => c >= 0; case _ => c != 0 }
  }
}

final class TesseraPairFilter(h: Long, s: TesseraCrossSpec, xPack: TesseraPacking, yPack: TesseraPacking) {
  private lazy val xd = if (s.xDict && xPack == null) (TesseraNative.xStringBytes(h), TesseraNative.xStringOffsets(h))
                        else (null, null)
  private lazy val yd = if (s.yDict && !s.symmetric && yPack == null) (TesseraNative.yStringBytes(h), TesseraNative.yStringOffsets(h))
                        else xd
  def pass(a: Long, b: Long): Boolean = (0 until (if (s.symmetric) 2 else 1)).exists { o =>
    val xv = if (o == 0) a else b
    val yv = if (o == 0) b else a
    val xc = if (xPack != null) xPack.unpack(xv) else TesseraPairFilter.cols(xv, s.xDict, xd._1, xd._2, s.xTypes, s.xNull)
    val yc = if (yPack != null) yPack.unpack(yv)
             else TesseraPairFilter.cols(yv, s.yDict, yd._1, yd._2, s.yTypes,
               if (s.symmetric) s.xNull else s.yNull)
    s.filters.forall { case (xi, yi, op) => TesseraPairFilter.pass(xc(xi), yc(yi), op) }
  }
}

object TesseraEvalModes {
  def ok(s: Sum, m: Multiply, int: Boolean, long: Boolean, short: Boolean): Boolean = {
    val sm = s.evalContext.evalMode
    val mm = m.evalContext.evalMode
    if (sm == EvalMode.TRY || mm == EvalMode.TRY || short) false
    else if (!int) true
    else sm == mm && (mm == EvalMode.ANSI || long)
  }
  def okAvg(m: Multiply, int: Boolean, short: Boolean): Boolean = {
    val mm = m.evalContext.evalMode
    mm != EvalMode.TRY && !short && (!int || mm == EvalMode.ANSI)
  }
  def check(h: Long, vType: DataType, sum: Boolean = true): Unit = {
    val (bits, name) = vType match { case LongType => (64, "long"); case _ => (32, "integer") }
    val ov = TesseraNative.overflow(h, bits, if (sum) 64 else 0)
    if ((ov & 1) != 0) throw org.apache.spark.sql.tessera.TesseraErrors.arithmeticOverflow(s"$name overflow", "try_multiply")
    if ((ov & 2) != 0) throw org.apache.spark.sql.tessera.TesseraErrors.arithmeticOverflow("long overflow", "try_add")
  }
}

object TesseraRun {
  def handle(h: Long, what: String): Long =
    if (h == 0L) throw new IllegalStateException(s"tessera: out of memory ($what)") else h
  def check(alive: () => Boolean): Unit =
    if (!alive()) throw new InterruptedException("tessera: the statement was cancelled")
  def run(h: Long, alive: () => Boolean, go: => String): Unit = {
    val runner = Thread.currentThread()
    @volatile var running = true
    val watcher = new Thread(() => {
      while (running) {
        if (runner.isInterrupted || !alive()) TesseraNative.cancel(h)
        try Thread.sleep(10) catch { case _: InterruptedException => }
      }
    })
    watcher.setDaemon(true)
    watcher.start()
    val err = try go finally {
      running = false
      watcher.interrupt()
      var interrupted = false
      var joined = false
      while (!joined) {
        try { watcher.join(); joined = true } catch { case _: InterruptedException => interrupted = true }
      }
      if (interrupted) runner.interrupt()
    }
    if (err != null) {
      if (runner.isInterrupted || !alive() || TesseraNative.lastStatus() == -2) throw new InterruptedException(err)
      throw new IllegalStateException(err)
    }
  }
}

case class TesseraCrossSpec(kinds: Seq[(Int, Int)], kx: Seq[Int], ky: Seq[Int], kxTypes: Seq[DataType],
                            kyTypes: Seq[DataType], xIdx: Seq[Int], yIdx: Seq[Int], xTypes: Seq[DataType],
                            yTypes: Seq[DataType], vIdx: Int, wIdx: Int, vType: DataType, wType: DataType,
                            aggType: DataType, hasValue: Boolean = false, vInt: Boolean = false, ansi: Boolean = true,
                            distinctKeys: Boolean = false, minValue: Long = 0L, topk: Long = -1L,
                            filters: Seq[(Int, Int, Int)] = Nil, two: Boolean = false, sumType: DataType = NullType,
                            symmetric: Boolean = false, sumCheck: Boolean = true, dec: Boolean = false,
                            decScale: Int = 0, avgAnsi: Boolean = true, decArgPrec: Int = 0, xNull: Seq[Boolean] = Nil,
                            yNull: Seq[Boolean] = Nil, groupTopk: Long = -1L, groupOf: Int = 0,
                            manySums: Seq[(Seq[Int], Seq[Int])] = Nil, manyNull: Boolean = false,
                            manyCount: Seq[Boolean] = Nil, manyBits: Seq[Int] = Nil,
                            manyTypes: Seq[(Seq[DataType], Seq[DataType])] = Nil, manyOps: Seq[Int] = Nil,
                            manyCombine: Seq[Int] = Nil, manyDistinct: Seq[Int] = Nil,
                            outer: Boolean = false, rowOps: Seq[Int] = Nil, rowX: Seq[Int] = Nil, rowY: Seq[Int] = Nil,
                            manyOuterNull: Long = 0L, manyOuterV: Seq[Double] = Nil, manyOuterIV: Seq[Long] = Nil,
                            yOuter: Seq[Any] = Nil, rowErrX: Seq[Int] = Nil, rowErrY: Seq[Int] = Nil,
                            raiseX: Seq[Expression] = Nil, raiseY: Seq[Expression] = Nil, scalar: Boolean = false,
                            manyDec: Seq[(Int, Int)] = Nil, manyPow: Seq[(Seq[Int], Seq[Int])] = Nil,
                            manyStat: Seq[(Int, Seq[Int], Expression)] = Nil) {
  private def single(t: Seq[DataType]) = t.size == 1 && TesseraCross.heldAsLong(t.head)
  def manyText(m: Int): Int =
    if (manyOps.lift(m).getOrElse(0) == 0 || m >= manyTypes.size) 0
    else if (manyTypes(m)._1 == Seq(StringType)) 1 else if (manyTypes(m)._2 == Seq(StringType)) 2 else 0
  def manyCoded(m: Int): Boolean =
    m < manyTypes.size && (manyTypes(m)._1 == Seq(StringType) || manyTypes(m)._2 == Seq(StringType))
  def kStr: Boolean = !single(kxTypes)
  def xDict: Boolean = !single(xTypes) || xNull.contains(true)
  def yDict: Boolean = !single(yTypes) || yNull.contains(true)
}

object TesseraTuple {
  def encode(r: InternalRow, idx: Seq[Int], types: Seq[DataType], out: ByteArrayOutputStream,
             nulls: Seq[Boolean] = Nil): Unit = {
    val b = java.nio.ByteBuffer.allocate(8).order(java.nio.ByteOrder.LITTLE_ENDIAN)
    for (c <- idx.indices) {
      b.clear()
      if (nulls.nonEmpty && nulls(c)) out.write(if (r.isNullAt(idx(c))) 0 else 1)
      if (nulls.nonEmpty && nulls(c) && r.isNullAt(idx(c))) {
      } else if (types(c) == StringType || TesseraCross.isTextKey(types(c))) {
        val u = TesseraCross.bytesOf(r, idx(c), types(c))
        b.putInt(u.length)
        out.write(b.array, 0, 4)
        out.write(u, 0, u.length)
      } else {
        b.putLong(TesseraCross.int(r, idx(c), types(c)))
        out.write(b.array, 0, 8)
      }
    }
  }
  def decode(bytes: Array[Byte], from: Int, until: Int, types: Seq[DataType], nulls: Seq[Boolean] = Nil): Array[Any] = {
    val b = java.nio.ByteBuffer.wrap(bytes, from, until - from).order(java.nio.ByteOrder.LITTLE_ENDIAN)
    types.indices.map { c =>
      val t = types(c)
      if (nulls.nonEmpty && nulls(c) && b.get() == 0) null
      else if (t == StringType || TesseraCross.isTextKey(t)) {
        val n = b.getInt()
        val s = TesseraCross.valueOf(bytes, b.position(), n, t)
        b.position(b.position() + n)
        s
      } else b.getLong(): Any
    }.toArray
  }
}

final case class TesseraPacking(mins: Array[Long], shifts: Array[Int], widths: Array[Int], nulls: Array[Boolean]) {
  def pack(b: Array[Byte], o: Array[Int], n: Int): Array[Long] = {
    val out = new Array[Long](n)
    var i = 0
    while (i < n) {
      var q = o(i)
      var code = 0L
      var c = 0
      while (c < mins.length) {
        var f = 0L
        if (nulls(c) && b(q) == 0) q += 1
        else {
          if (nulls(c)) q += 1
          f = TesseraPacking.le(b, q) - mins(c) + (if (nulls(c)) 1L else 0L)
          q += 8
        }
        code |= f << shifts(c)
        c += 1
      }
      out(i) = code
      i += 1
    }
    out
  }
  def unpack(v: Long): Array[Any] = {
    val r = new Array[Any](mins.length)
    var c = 0
    while (c < mins.length) {
      val f = (v >>> shifts(c)) & ((1L << widths(c)) - 1)
      r(c) = if (nulls(c) && f == 0) null else f - (if (nulls(c)) 1L else 0L) + mins(c)
      c += 1
    }
    r
  }
}

object TesseraPacking {
  def le(b: Array[Byte], q: Int): Long = {
    var v = 0L
    var i = 7
    while (i >= 0) { v = (v << 8) | (b(q + i) & 0xffL); i -= 1 }
    v
  }
  def of(parts: Seq[(Array[Byte], Array[Int], Int)], types: Seq[DataType], nullable: Seq[Boolean]): TesseraPacking = {
    if (!types.forall(TesseraCross.heldAsLong)) return null
    val nc = types.size
    val nulls = if (nullable.isEmpty) Array.fill(nc)(false) else nullable.toArray
    val mn = Array.fill(nc)(Long.MaxValue)
    val mx = Array.fill(nc)(Long.MinValue)
    for ((b, o, n) <- parts) {
      var i = 0
      while (i < n) {
        var q = o(i)
        var c = 0
        while (c < nc) {
          if (nulls(c) && b(q) == 0) q += 1
          else {
            if (nulls(c)) q += 1
            val v = le(b, q)
            q += 8
            if (v < mn(c)) mn(c) = v
            if (v > mx(c)) mx(c) = v
          }
          c += 1
        }
        i += 1
      }
    }
    val widths = new Array[Int](nc)
    val shifts = new Array[Int](nc)
    var total = 0
    for (c <- 0 until nc) {
      if (mn(c) > mx(c)) { mn(c) = 0L; mx(c) = 0L }
      val range = mx(c) - mn(c)
      val top = if (nulls(c)) range + 1 else range
      if (range < 0 || top < 0) return null
      widths(c) = 64 - java.lang.Long.numberOfLeadingZeros(top)
      shifts(c) = total
      total += widths(c)
      if (total > 63) return null
    }
    TesseraPacking(mn, shifts, widths, nulls)
  }
}

object TesseraCross extends PredicateHelper {
  def isInt(t: DataType): Boolean = t == IntegerType || t == LongType || t == ShortType
  def isTemporal(t: DataType): Boolean = t == DateType || t == TimestampType || t == TimestampNTZType
  def rowKey(r: InternalRow, i: Int, t: DataType): Long = t match {
    case DoubleType | FloatType =>
      val k = floatKey(if (t == DoubleType) r.getDouble(i) else r.getFloat(i).toDouble)
      if (k >= 0) k else k ^ Long.MaxValue
    case _ => int(r, i, t)
  }
  def floatKey(d: Double): Long = java.lang.Double.doubleToLongBits(if (d == 0.0) 0.0 else d)
  def isDec18(t: DataType): Boolean = t match { case d: DecimalType => d.precision <= 18 && d.scale >= 0; case _ => false }
  def textSums(types: Seq[Seq[DataType]]): Seq[Int] = types.indices.filter(m => types(m) == Seq(StringType))
  def heldAsLong(t: DataType): Boolean = isInt(t) || isTemporal(t)
  def isTextKey(t: DataType): Boolean = t.isInstanceOf[DecimalType] || t == BooleanType
  def bytesOf(r: InternalRow, i: Int, t: DataType): Array[Byte] = t match {
    case StringType => r.getUTF8String(i).getBytes
    case d: DecimalType => r.getDecimal(i, d.precision, d.scale).toJavaBigDecimal.toPlainString.getBytes("UTF-8")
    case _ => (if (r.getBoolean(i)) "t" else "f").getBytes("UTF-8")
  }
  def valueOf(b: Array[Byte], from: Int, n: Int, t: DataType): Any = t match {
    case StringType => UTF8String.fromBytes(b, from, n)
    case d: DecimalType => Decimal(new java.math.BigDecimal(new String(b, from, n, "UTF-8")), d.precision, d.scale)
    case _ => b(from) == 't'.toByte
  }
  def comparable(a: DataType, b: DataType): Boolean =
    (isInt(a) && isInt(b)) || (a == StringType && b == StringType) || (isTemporal(a) && a == b) || (isTextKey(a) && a == b)
  private def isKey(t: DataType): Boolean = isInt(t) || t == StringType || TesseraCross.isTemporal(t) || isTextKey(t)
  private def notNull(p: LogicalPlan, a: Attribute): Boolean = !a.nullable || p.constraints.exists {
    case IsNotNull(b: Attribute) => b.exprId == a.exprId
    case _ => false
  }
  def int(r: InternalRow, i: Int, t: DataType): Long = t match {
    case LongType | TimestampType | TimestampNTZType => r.getLong(i); case ShortType => r.getShort(i).toLong
    case ByteType => r.getByte(i).toLong
    case d: DecimalType => r.getDecimal(i, d.precision, d.scale).toUnscaledLong
    case DoubleType => floatKey(r.getDouble(i)); case FloatType => floatKey(r.getFloat(i).toDouble)
    case _ => r.getInt(i).toLong
  }
  def statOp(f: AggregateFunction): Int = f match {
    case _: VariancePop => 1
    case v: VarianceSamp if v.nullOnDivideByZero => 2
    case _: StddevPop => 3
    case v: StddevSamp if v.nullOnDivideByZero => 4
    case _: CovPopulation => 5
    case v: CovSample if v.nullOnDivideByZero => 6
    case v: Corr if v.nullOnDivideByZero => 7
    case _ => 0
  }

  def joinBelow(p: LogicalPlan): Option[(Join, Map[ExprId, Attribute], Seq[Alias])] = TesseraStrategy.through(p) match {
    case (j: Join, names) => Some((j, names, Nil))
    case (Project(list, c), names) if list.forall { case _: AttributeReference | _: Alias => true; case _ => false } =>
      TesseraStrategy.through(c) match {
        case (j: Join, inner) =>
          val renames = list.collect { case a @ Alias(r: AttributeReference, _) => a.exprId -> inner.getOrElse(r.exprId, r.toAttribute) }
          val computed = list.collect { case a @ Alias(e, _) if !e.isInstanceOf[AttributeReference] =>
            Alias(TesseraStrategy.unname(e, inner), a.name)(a.exprId) }
          val all = inner ++ renames
          Some((j, names.map { case (k, v) => k -> all.getOrElse(v.exprId, v) } ++ all, computed))
        case _ => None
      }
    case _ => None
  }

  def safeGroup(e: Expression): Boolean = {
    def lit(x: Expression): Option[Long] = x match {
      case Literal(v: java.lang.Number, t) if isInt(t) => Some(v.longValue)
      case _ => None
    }
    e.deterministic && (e match {
      case _: AttributeReference => true
      case l: Literal => l.value != null
      case m: Remainder => lit(m.right).exists(_ != 0) && safeGroup(m.left)
      case m: Pmod => lit(m.right).exists(_ != 0) && safeGroup(m.left)
      case m: IntegralDivide => lit(m.right).exists(v => v != 0 && v != -1) && safeGroup(m.left)
      case u: Upper => safeGroup(u.child)
      case u: Lower => safeGroup(u.child)
      case u: Substring => u.pos.foldable && u.len.foldable && safeGroup(u.str)
      case u: Concat => u.children.forall(c => c.dataType == StringType && safeGroup(c))
      case u: ConcatWs => u.children.forall(c => c.dataType == StringType && safeGroup(c))
      case c: Cast => ((c.dataType == StringType && (isInt(c.child.dataType) || c.child.dataType == DateType)) ||
                       (c.dataType == LongType && isInt(c.child.dataType)) ||
                       (isTemporal(c.dataType) && c.child.dataType == DateType)) && safeGroup(c.child)
      case t: TruncDate => t.format.foldable && safeGroup(t.date)
      case t: TruncTimestamp => t.format.foldable && safeGroup(t.timestamp)
      case f @ (_: Year | _: Month | _: DayOfMonth | _: Quarter | _: DayOfWeek | _: DayOfYear | _: Hour | _: Minute) =>
        f.children.forall(safeGroup)
      case c: Coalesce => c.children.forall(safeGroup)
      case _ => false
    })
  }

  def safeWeight(e: Expression): Boolean = {
    def arith(b: BinaryArithmetic, mode: EvalMode.Value): Boolean =
      (b.dataType == DoubleType || isInt(b.dataType) && mode == EvalMode.LEGACY) && safeWeight(b.left) && safeWeight(b.right)
    e.deterministic && (e match {
      case _: AttributeReference => true
      case l: Literal => l.value != null
      case a: Add => arith(a, a.evalContext.evalMode)
      case s: Subtract => arith(s, s.evalContext.evalMode)
      case m: Multiply => arith(m, m.evalContext.evalMode)
      case u: UnaryMinus => (u.dataType == DoubleType || isInt(u.dataType) && !u.failOnError) && safeWeight(u.child)
      case c: Cast => ((c.dataType == DoubleType && (isInt(c.child.dataType) || c.child.dataType == DoubleType)) ||
                       (c.dataType == LongType && isInt(c.child.dataType))) && safeWeight(c.child)
      case c: CaseWhen => c.elseValue.forall(safeWeight) && c.branches.forall { case (p, v) => safeCond(p) && safeWeight(v) }
      case i: If => safeCond(i.predicate) && safeWeight(i.trueValue) && safeWeight(i.falseValue)
      case c: Coalesce => c.children.forall(safeWeight)
      case u: UnscaledValue => safeWeight(u.child)
      case _ => false
    })
  }

  def safeString(e: Expression): Boolean = e.deterministic && e.dataType == StringType && (e match {
    case _: AttributeReference => true
    case u: Upper => safeString(u.child)
    case l: Lower => safeString(l.child)
    case _ => false
  })

  def raisingWeight(e: Expression): Boolean = {
    def int(t: DataType) = t == IntegerType || t == LongType
    e.deterministic && (e match {
      case a: AttributeReference => int(a.dataType) || a.dataType == DoubleType
      case l: Literal => l.value != null && (int(l.dataType) || l.dataType == DoubleType)
      case b: BinaryArithmetic if b.isInstanceOf[Add] || b.isInstanceOf[Subtract] || b.isInstanceOf[Multiply] ||
          b.isInstanceOf[Divide] || b.isInstanceOf[Remainder] || b.isInstanceOf[IntegralDivide] =>
        (int(b.dataType) || b.dataType == DoubleType) && b.evalMode != EvalMode.TRY && b.children.forall(raisingWeight)
      case u: UnaryMinus => (int(u.dataType) || u.dataType == DoubleType) && raisingWeight(u.child)
      case c: Cast => (c.dataType == LongType || c.dataType == DoubleType) && int(c.child.dataType) && raisingWeight(c.child)
      case _ => false
    })
  }

  def legacyOf(e: Expression): Expression = e.transformUp {
    case a: Add => a.copy(evalContext = a.evalContext.copy(evalMode = EvalMode.LEGACY))
    case s: Subtract => s.copy(evalContext = s.evalContext.copy(evalMode = EvalMode.LEGACY))
    case m: Multiply => m.copy(evalContext = m.evalContext.copy(evalMode = EvalMode.LEGACY))
    case d: Divide => d.copy(evalContext = d.evalContext.copy(evalMode = EvalMode.LEGACY))
    case r: Remainder => r.copy(evalContext = r.evalContext.copy(evalMode = EvalMode.LEGACY))
    case d: IntegralDivide => d.copy(evalContext = d.evalContext.copy(evalMode = EvalMode.LEGACY))
    case u: UnaryMinus => u.copy(failOnError = false)
  }

  def errorFlag(e: Expression): Expression =
    e.collect { case a: AttributeReference => a }.distinct.map(IsNotNull(_): Expression).foldLeft(IsNull(TryEval(e)): Expression)(And(_, _))

  def safeCond(e: Expression): Boolean = {
    def operand(x: Expression) = safeWeight(x) || safeGroup(x)
    e.deterministic && (e match {
      case _: AttributeReference | _: Literal => e.dataType == BooleanType
      case b: BinaryComparison => b.left.dataType == b.right.dataType && operand(b.left) && operand(b.right)
      case And(l, r) => safeCond(l) && safeCond(r)
      case Or(l, r) => safeCond(l) && safeCond(r)
      case Not(c) => safeCond(c)
      case IsNull(c) => operand(c)
      case IsNotNull(c) => operand(c)
      case In(v, list) => operand(v) && list.forall(x => x.foldable && x.dataType == v.dataType)
      case _ => false
    })
  }

  def unfiltered(agg: Aggregate, j: Join, names: Map[ExprId, Attribute], nullOk: Boolean): Option[Aggregate] = {
    val filtered = agg.aggregateExpressions.exists(_.find {
      case ae: AggregateExpression => ae.filter.isDefined
      case _ => false
    }.isDefined)
    if (!filtered) return Some(agg)
    if (!nullOk) return None
    def sideOf(e: Expression): Int = {
      val r = TesseraStrategy.unname(e, names).references
      if (r.isEmpty) -1 else if (r.subsetOf(j.left.outputSet)) 0 else if (r.subsetOf(j.right.outputSet)) 1 else 2
    }
    def safe(e: Expression) = safeWeight(TesseraStrategy.unname(e, names))
    var ok = true
    val out = agg.aggregateExpressions.map(_.transformDown {
      case ae @ AggregateExpression(f, Complete, false, Some(p), _)
          if (sideOf(p) == 0 || sideOf(p) == 1) && safeCond(TesseraStrategy.unname(p, names)) =>
        val ps = sideOf(p)
        def pick(x: Expression): Expression = CaseWhen(Seq((p, x)), None)
        val arg = f match {
          case c: Count if c.children == Seq(Literal(1)) => Some(pick(Literal(1)))
          case _ if f.children.size == 1 =>
            val x = f.children.head
            (x, sideOf(x)) match {
              case (_, s) if s == ps && safe(x) => Some(pick(x))
              case (b: BinaryArithmetic, 2) if (b.isInstanceOf[Multiply] || b.isInstanceOf[Add] || b.isInstanceOf[Subtract]) &&
                  Set(sideOf(b.left), sideOf(b.right)) == Set(0, 1) && safe(b.left) && safe(b.right) =>
                Some(if (sideOf(b.left) == ps) b.withNewChildren(Seq(pick(b.left), b.right))
                     else b.withNewChildren(Seq(b.left, pick(b.right))))
              case (_, s) if (s == 0 || s == 1) && safe(x) && !f.isInstanceOf[Count] => (x.dataType match {
                  case DoubleType => Some(Literal(1.0))
                  case IntegerType => Some(Literal(1))
                  case LongType => Some(Literal(1L))
                  case _ => None
                }).map(one => Multiply(x, pick(one)))
              case _ => None
            }
          case _ => None
        }
        arg match {
          case Some(a) => ae.copy(aggregateFunction = f.withNewChildren(Seq(a)).asInstanceOf[AggregateFunction], filter = None)
          case None => ok = false; ae
        }
      case ae: AggregateExpression if ae.filter.isDefined => ok = false; ae
    }.asInstanceOf[NamedExpression])
    if (ok) Some(agg.copy(aggregateExpressions = out)) else None
  }

  def matchCross(given: Aggregate, nullOk: Boolean = false): Option[(TesseraCrossSpec, LogicalPlan, LogicalPlan,
                                          Option[(Seq[Attribute], Seq[NamedExpression])], LogicalPlan, LogicalPlan)] =
    joinBelow(given.child) match {
    case Some((j, names, computed)) if (j.joinType == Inner || (nullOk && (j.joinType == LeftOuter || j.joinType == RightOuter))) &&
        j.condition.isDefined =>
      val agg = unfiltered(given, j, names, nullOk).getOrElse(return None)
      val outer = j.joinType != Inner
      val padSide = if (j.joinType == LeftOuter) 1 else 0
      val grouped = agg.groupingExpressions.flatMap(g => TesseraStrategy.unname(g, names).references.map(_.exprId)).toSet
      if (computed.exists(a => !grouped(a.exprId))) return None
      val onLeft = computed.filter(a => a.references.subsetOf(j.left.outputSet))
      val onRight = computed.filter(a => !onLeft.contains(a) && a.references.subsetOf(j.right.outputSet))
      def raisingGroup(a: Alias) = nullOk && !safeGroup(a.child) &&
        (a.child.dataType == IntegerType || a.child.dataType == LongType) && raisingWeight(a.child)
      if (onLeft.size + onRight.size != computed.size || !computed.forall(a => safeGroup(a.child) || raisingGroup(a)))
        return None
      val padGroups = if (!outer) Nil else if (padSide == 1) onRight else onLeft
      val casts = agg.aggregateExpressions.flatMap(_.collect {
          case m: Multiply => Seq(m.left, m.right)
          case a: Add => Seq(a.left, a.right)
          case s: Subtract => Seq(s.left, s.right)
        }.flatten)
        .map(e => TesseraStrategy.unname(e, names)).collect {
          case c @ Cast(a: AttributeReference, DoubleType, _, _) if isInt(a.dataType) || a.dataType.isInstanceOf[DecimalType] => c
        }
      val avgCasts = if (!nullOk) Nil else agg.aggregateExpressions.flatMap(_.collect {
          case AggregateExpression(a: Average, Complete, false, None, _) if a.dataType == DoubleType => a.child
        }).map(e => TesseraStrategy.unname(e, names)).filter { e =>
          (e.dataType == IntegerType || e.dataType == LongType) && e.references.nonEmpty &&
          (e.references.subsetOf(j.left.outputSet) || e.references.subsetOf(j.right.outputSet)) &&
          (e.isInstanceOf[AttributeReference] || safeWeight(e) || raisingWeight(e))
        }.map(e => Cast(e, DoubleType))
      val castCols = (casts ++ avgCasts).foldLeft(Seq.empty[(Expression, Alias)]) { (acc, c) =>
        if (acc.exists(_._1.semanticEquals(c))) acc else acc :+ (c -> Alias(c, "tessera_w")())
      }
      def castCol(e: Expression): Expression = castCols.find(_._1.semanticEquals(e)).map(_._2.toAttribute).getOrElse(e)
      val keyExprs = splitConjunctivePredicates(j.condition.get).collect { case EqualTo(a, b) => Seq(a, b) }.flatten
        .filter(e => !e.isInstanceOf[AttributeReference] && safeGroup(e) && e.references.nonEmpty &&
          (e.references.subsetOf(j.left.outputSet) || e.references.subsetOf(j.right.outputSet)))
      val keyCols = keyExprs.foldLeft(castCols) { (acc, e) =>
        if (acc.exists(_._1.semanticEquals(e))) acc else acc :+ (e -> Alias(e, "tessera_k")())
      }.drop(castCols.size)
      def keyCol(e: Expression): Expression = keyCols.find(_._1.semanticEquals(e)).map(_._2.toAttribute).getOrElse(e)
      val padded = if (!outer) AttributeSet.empty else if (padSide == 1) j.right.outputSet else j.left.outputSet
      def padValue(e: Expression): Option[Any] =
        scala.util.Try(e.transform { case a: AttributeReference => Literal(null, a.dataType) }.eval()).toOption
      if (padGroups.exists(a => padValue(a.child).isEmpty)) return None
      def computedWeights(e: Expression, top: Boolean = false): Seq[Expression] = e match {
        case _: AttributeReference | _: Literal => Nil
        case c: Cast if castCols.exists(_._1.semanticEquals(c)) => Nil
        case _ if e.references.nonEmpty &&
            ((e.dataType == IntegerType || e.dataType == LongType || e.dataType == DoubleType) &&
              (safeWeight(e) || raisingWeight(e)) || top && safeString(e)) &&
            (e.references.subsetOf(j.left.outputSet) || e.references.subsetOf(j.right.outputSet)) &&
            (!e.references.subsetOf(padded) || padValue(e).isDefined) => Seq(e)
        case _ => e.children.flatMap(computedWeights(_))
      }
      val weightCols = agg.aggregateExpressions.flatMap(_.collect {
          case AggregateExpression(f @ (_: Sum | _: Average | _: Min | _: Max), Complete, false, None, _) => f.children.head
          case AggregateExpression(c: Count, Complete, _, None, _) if c.children.size == 1 => c.children.head
        }).map(e => TesseraStrategy.unname(e, names)).flatMap(computedWeights(_, top = true))
        .foldLeft(castCols ++ keyCols) { (acc, e) =>
          if (acc.exists(_._1.semanticEquals(e))) acc else acc :+ (e -> Alias(e, "tessera_v")())
        }.drop(castCols.size + keyCols.size)
      def weightCol(e: Expression): Expression = weightCols.find(_._1.semanticEquals(e)).map(_._2.toAttribute).getOrElse(e)
      val raising = weightCols.filter { case (e, _) => !safeWeight(e) && !safeString(e) } ++
        computed.filter(raisingGroup).map(a => a.child -> a) ++
        castCols.collect { case (Cast(e, DoubleType, _, _), a) if !e.isInstanceOf[AttributeReference] && !safeWeight(e) => e -> a }
      val errCols = raising.map(_._1).foldLeft(Seq.empty[Expression]) { (acc, e) =>
        if (acc.exists(_.semanticEquals(e))) acc else acc :+ e
      }.map(e => e -> Alias(errorFlag(e), "tessera_err")())
      def unraised(a: Alias): Alias =
        raising.find(_._2 eq a).map(_ => Alias(legacyOf(a.child), a.name)(exprId = a.exprId)).getOrElse(a)
      val wLeft = (castCols ++ keyCols ++ weightCols ++ errCols).map(_._2).filter(a => a.references.subsetOf(j.left.outputSet))
      val wRight = (castCols ++ keyCols ++ weightCols ++ errCols).map(_._2)
        .filter(a => !wLeft.contains(a) && a.references.subsetOf(j.right.outputSet))
      val scalar = agg.groupingExpressions.isEmpty
      val gRefs = agg.groupingExpressions.map(g => TesseraStrategy.unname(g, names).references)
      val leftSet = j.left.outputSet ++ AttributeSet(onLeft.map(_.toAttribute))
      val rightSet = j.right.outputSet ++ AttributeSet(onRight.map(_.toAttribute))
      val (gLeft, gRight) = (gRefs.exists(r => r.nonEmpty && r.subsetOf(leftSet)), gRefs.exists(r => r.nonEmpty && r.subsetOf(rightSet)))
      if (!gLeft && !gRight && !scalar) return None
      val one = Alias(Literal(0L), "tessera_one")()
      val oneR = Alias(Literal(0L), "tessera_one")()
      val (oneLeft, oneRight) = if (gLeft && gRight) (Nil, Nil) else if (gLeft) (Nil, Seq(one))
                                else if (gRight) (Seq(one), Nil) else (Seq(one), Seq(oneR))
      def isOne(a: Attribute) = a.exprId == one.exprId || a.exprId == oneR.exprId
      val l = if (onLeft.isEmpty && wLeft.isEmpty && oneLeft.isEmpty) j.left
              else Project(j.left.output ++ (onLeft ++ wLeft).map(unraised) ++ oneLeft, j.left)
      val r = if (onRight.isEmpty && wRight.isEmpty && oneRight.isEmpty) j.right
              else Project(j.right.output ++ (onRight ++ wRight).map(unraised) ++ oneRight, j.right)
      def pos(e: Expression): Option[(Int, Int)] = weightCol(e) match {
        case a: AttributeReference =>
          val i = l.output.indexWhere(_.exprId == a.exprId)
          val k = r.output.indexWhere(_.exprId == a.exprId)
          if (i >= 0) Some((i, 0)) else if (k >= 0) Some((k, 1)) else None
        case _ => None
      }
      val gs = agg.groupingExpressions.map(g => pos(TesseraStrategy.unname(g, names)))
      if (gs.exists(_.isEmpty)) return None
      val sx = if (outer) 1 - padSide else gs.headOption.map(_.get._2).getOrElse(0)
      val (xp, yp) = if (sx == 0) (l, r) else (r, l)
      def errIn(p: LogicalPlan): Seq[(Int, Expression)] = errCols.flatMap { case (e, a) =>
        val i = p.output.indexWhere(_.exprId == a.exprId)
        if (i >= 0) Some((i, e)) else None
      }
      val (errX, errY) = (errIn(xp), errIn(yp))
      def oneIn(p: LogicalPlan) = Seq(p.output.indexWhere(isOne))
      val xIdx = Some(gs.flatten.filter(_._2 == sx).map(_._1).distinct).filter(_.nonEmpty).getOrElse(oneIn(xp))
      val yIdx = Some(gs.flatten.filter(_._2 != sx).map(_._1).distinct).filter(_.nonEmpty).getOrElse(oneIn(yp))
      if (xIdx.contains(-1) || yIdx.contains(-1)) return None
      def sides(a: Expression, b: Expression): Option[(Int, Int, Boolean)] = (pos(a), pos(b)) match {
        case (Some((i, s)), Some((k, t))) if s != t => Some(if (s == sx) (i, k, true) else (k, i, false))
        case _ => None
      }
      val kx = ArrayBuffer[Int](); val ky = ArrayBuffer[Int]()
      val filters = ArrayBuffer[(Int, Int, Int)]()
      def widened(e: Expression): Expression = e match {
        case Cast(a: AttributeReference, t, _, _) if isInt(a.dataType) && isInt(t) && t.defaultSize >= a.dataType.defaultSize => a
        case _ => e
      }
      val rowOps = scala.collection.mutable.ArrayBuffer[Int]()
      val rowX = scala.collection.mutable.ArrayBuffer[Int]()
      val rowY = scala.collection.mutable.ArrayBuffer[Int]()
      def filter(a: Expression, b: Expression, op: Int): Unit = sides(widened(a), widened(b)) match {
        case Some((i, k, leftX)) =>
          val o = if (leftX) op else op match { case 0 => 2; case 1 => 3; case 2 => 0; case 3 => 1; case o => o }
          if (!outer && xIdx.contains(i) && yIdx.contains(k)) filters += ((xIdx.indexOf(i), yIdx.indexOf(k), o))
          else {
            val (tx, ty) = (xp.output(i).dataType, yp.output(k).dataType)
            val fl = (tx == DoubleType || tx == FloatType) && tx == ty
            def narrow(t: DataType) = t == IntegerType || t == ShortType || t == ByteType
            if (!nullOk || o > 5 || (o == 5 && !(narrow(tx) && narrow(ty))) || rowOps.size == 4 ||
                !((isInt(tx) && isInt(ty)) || (isTemporal(tx) && tx == ty) || fl))
              throw new NoSuchElementException
            rowOps += o + 1
            rowX += i
            rowY += k
          }
        case _ => throw new NoSuchElementException
      }
      try {
        for (c <- splitConjunctivePredicates(j.condition.get)) c match {
          case EqualTo(a, b) => sides(keyCol(a), keyCol(b)) match {
            case Some((i, k, _)) => kx += i; ky += k
            case None => return None
          }
          case LessThan(a, b) => filter(a, b, 0)
          case LessThanOrEqual(a, b) => filter(a, b, 1)
          case GreaterThan(a, b) => filter(a, b, 2)
          case GreaterThanOrEqual(a, b) => filter(a, b, 3)
          case Not(EqualTo(a, b)) => filter(a, b, 4)
          case Not(EqualNullSafe(a, b)) => filter(a, b, 5)
          case _ => return None
        }
      } catch { case _: NoSuchElementException => return None }
      if (kx.isEmpty) return None
      val kxTypes = kx.map(xp.output(_).dataType).toSeq
      val kyTypes = ky.map(yp.output(_).dataType).toSeq
      if (kxTypes.zip(kyTypes).exists { case (a, b) => !comparable(a, b) })
        return None
      val xTypes = xIdx.map(xp.output(_).dataType)
      val yTypes = yIdx.map(yp.output(_).dataType)
      if (!xIdx.forall(i => isKey(xp.output(i).dataType)) || !yIdx.forall(i => isKey(yp.output(i).dataType))) return None
      val xNull = xIdx.map(i => !notNull(xp, xp.output(i)))
      val yNull = yIdx.map(i => outer || !notNull(yp, yp.output(i)))
      if (filters.exists { case (xi, yi, op) => !comparable(xTypes(xi), yTypes(yi)) || (isTextKey(xTypes(xi)) && op < 4) }) return None
      var vIdx = -1
      var wIdx = -1
      var hasValue = false
      var aggType: DataType = LongType
      var vInt = false
      var ansi = true
      var distinct = false
      var countAgg: Option[Expression] = None
      var sumAgg: Option[Expression] = None
      var avgAgg: Option[Expression] = None
      var sumType: DataType = NullType
      val kinds = ArrayBuffer[(Int, Int)]()
      def num(t: DataType) = isInt(t) || t == DoubleType || isDec(t)
      def isDec(t: DataType) = t match { case d: DecimalType => d.precision <= 18 && d.scale >= 0; case _ => false }
      def digits(t: DataType) = t match { case d: DecimalType => d.precision; case _ => 0 }
      def scaleOf(t: DataType) = t match { case d: DecimalType => d.scale; case _ => 0 }
      var dec = false
      var decScale = 0
      var decArgPrec = 0
      var avgAnsi = true
      var argOf: Option[Expression] = None
      def arg(child: Expression, prodOk: (Multiply, DataType, DataType) => Boolean, colOk: DataType => Boolean,
              colAnsi: Boolean): Boolean = argOf.forall(_.semanticEquals(child)) && {
        val ok = weightCol(child) match {
          case m: Multiply =>
            (pos(castCol(m.left)), pos(castCol(m.right))) match {
              case (Some((i, a)), Some((k, b))) if a != b =>
                val (vi, wi) = if (a == sx) (i, k) else (k, i)
                val vt = xp.output(vi).dataType
                val wt = yp.output(wi).dataType
                val decOk = !isDec(vt) && !isDec(wt) || isDec(vt) && isDec(wt) && digits(vt) + digits(wt) <= 18 &&
                  m.dataType == DecimalType(digits(vt) + digits(wt) + 1, scaleOf(vt) + scaleOf(wt))
                if (!num(vt) || !num(wt) || !notNull(xp, xp.output(vi)) || !notNull(yp, yp.output(wi)) ||
                    isInt(vt) != isInt(wt) || !decOk || !prodOk(m, vt, wt)) false
                else {
                  dec = isDec(vt)
                  decScale = scaleOf(vt) + scaleOf(wt)
                  decArgPrec = digits(vt) + digits(wt) + 1
                  vInt = isInt(vt) || dec
                  ansi = m.evalContext.evalMode == EvalMode.ANSI
                  vIdx = vi
                  wIdx = wi
                  true
                }
              case _ => false
            }
          case col: AttributeReference =>
            pos(col) match {
              case Some((i, side)) =>
                val p = if (side == sx) xp else yp
                val t = p.output(i).dataType
                if (!num(t) || !notNull(p, p.output(i)) || !colOk(t)) false
                else {
                  if (side == sx) vIdx = i else wIdx = i
                  dec = isDec(t)
                  decScale = scaleOf(t)
                  decArgPrec = digits(t)
                  vInt = isInt(t) || dec
                  ansi = colAnsi
                  true
                }
              case None => false
            }
          case _ => false
        }
        if (ok) {
          argOf = Some(child)
          hasValue = true
        }
        ok
      }
      val outs = agg.aggregateExpressions.map(e => TesseraStrategy.unname(e match { case Alias(c, _) => c; case o => o }, names))
      def partsOf(e: Expression): Seq[Expression] = e match {
        case a: AttributeReference => Seq(a)
        case ae: AggregateExpression => Seq(ae)
        case _: Literal => Nil
        case other => other.children.flatMap(partsOf)
      }
      val project = outs.exists(o => !o.isInstanceOf[AttributeReference] && !o.isInstanceOf[AggregateExpression])
      val parts = ArrayBuffer[Expression]()
      if (!project) parts ++= outs
      else for (o <- outs; p <- partsOf(o)) if (!parts.exists(_.semanticEquals(p))) parts += p
      if (project && outs.exists(o => !o.deterministic)) return None
      val sumExprs = parts.collect { case ae @ AggregateExpression(_: Sum, Complete, false, None, _) => ae }
      val differ = nullOk || sumExprs.exists(!_.semanticEquals(sumExprs.head))
      val manySums = ArrayBuffer[(Seq[Int], Seq[Int])]()
      val manyAggs = ArrayBuffer[Expression]()
      val manyCount = ArrayBuffer[Boolean]()
      val manyBits = ArrayBuffer[Int]()
      val manyTypes = ArrayBuffer[(Seq[DataType], Seq[DataType])]()
      var manyNull = false
      val manyAvgs = ArrayBuffer[(Expression, Int)]()
      val manyOpOf = scala.collection.mutable.Map[Int, Int]()
      val manyDecOf = scala.collection.mutable.Map[Int, (Int, Int)]()
      val manyPowOf = scala.collection.mutable.Map[Int, (Seq[Int], Seq[Int])]()
      val manyStats = ArrayBuffer[(Expression, (Int, Seq[Int], Expression))]()
      def factor(e: Expression): Option[Seq[(Int, Int)]] = pos(castCol(e)).filter { case (i, side) =>
        val p = if (side == sx) xp else yp
        p.output(i).dataType == DoubleType && (notNull(p, p.output(i)) || nullOk && { manyNull = true; true })
      }.map(Seq(_))
      def chain(e: Expression): Option[Seq[(Int, Int)]] = (e match {
        case m: Multiply if m.dataType == DoubleType => (m.left, m.right) match {
          case (_: Multiply, _: Multiply) => None
          case (l, r: Multiply) => for (a <- chain(r); b <- factor(l)) yield a ++ b
          case (l, r) => for (a <- chain(l); b <- factor(r)) yield a ++ b
        }
        case _ => factor(e)
      }).filter(_.map(f => f._2 == sx).distinct.size == 1)
      def factors(e: Expression): Option[Seq[(Int, Int)]] = chain(e).orElse(e match {
        case m: Multiply if m.dataType == DoubleType =>
          for (a <- chain(m.left); b <- chain(m.right) if (a.head._2 == sx) != (b.head._2 == sx)) yield a ++ b
        case _ => None
      }).orElse(factor(e))
      val manyCombineOf = scala.collection.mutable.Map[Int, Int]()
      val manyDistinctOf = scala.collection.mutable.Map[Int, Int]()
      def combineOf(e: Expression): Option[(Seq[(Int, Int)], Int, Int)] = {
        val (lhs, rhs, plus, ansiOp) = e match {
          case a: Add => (a.left, a.right, true, a.evalContext.evalMode == EvalMode.ANSI)
          case s: Subtract => (s.left, s.right, false, s.evalContext.evalMode == EvalMode.ANSI)
          case _ => return None
        }
        val t = e.dataType
        val double = t == DoubleType
        if (!nullOk || !(double || (ansiOp && (t == LongType || t == IntegerType)))) return None
        def operand(o: Expression) = if (double) castCol(o) else widened(o)
        (pos(operand(lhs)), pos(operand(rhs))) match {
          case (Some(a), Some(b)) if (a._2 == sx) != (b._2 == sx) =>
            def col(f: (Int, Int)) = { val p = if (f._2 == sx) xp else yp; (p, p.output(f._1)) }
            if (Seq(a, b).exists { f => val ct = col(f)._2.dataType
                  ct != t && !(t == LongType && ct == IntegerType) }) return None
            if (Seq(a, b).exists { f => val (p, c) = col(f); !notNull(p, c) }) manyNull = true
            Some((Seq(a, b), if (double) 0 else if (t == LongType) 64 else 32, if (plus) 1 else if (a._2 == sx) 2 else 3))
          case _ => None
        }
      }
      def decFactors(e: Expression): Option[Seq[(Int, Int)]] = {
        def decCol(c: Expression): Option[(Int, Int)] = pos(c).filter { case (i, side) =>
          isDec18((if (side == sx) xp else yp).output(i).dataType)
        }
        def dp(t: DataType) = t.asInstanceOf[DecimalType].precision
        def ds(t: DataType) = t.asInstanceOf[DecimalType].scale
        e match {
          case m: Multiply if isDec18(m.left.dataType) && isDec18(m.right.dataType) &&
              m.dataType == DecimalType(dp(m.left.dataType) + dp(m.right.dataType) + 1, ds(m.left.dataType) + ds(m.right.dataType)) =>
            (decCol(m.left), decCol(m.right)) match {
              case (Some(a), Some(b)) if (a._2 == sx) != (b._2 == sx) => Some(Seq(a, b))
              case _ => None
            }
          case c if isDec18(c.dataType) => decCol(c).map(Seq(_))
          case _ => None
        }
      }
      if (differ) for (inner <- parts) {
        pos(inner) match {
          case Some((i, s)) if s == sx && xIdx.contains(i) => kinds += ((0, xIdx.indexOf(i)))
          case Some((i, s)) if s != sx && yIdx.contains(i) => kinds += ((1, yIdx.indexOf(i)))
          case Some(_) => return None
          case None =>
            inner match {
              case ae: AggregateExpression if countAgg.exists(_.semanticEquals(ae)) => kinds += ((2, 0))
              case AggregateExpression(c: Count, Complete, false, None, _) if countAgg.isEmpty && c.children.size == 1 &&
                  TesseraStrategy.countsAll(c.children.head, l, r) &&
                  !(outer && pos(c.children.head).exists(_._2 != sx)) =>
                countAgg = Some(inner)
                kinds += ((2, 0))
              case ae: AggregateExpression if manyAvgs.exists(_._1.semanticEquals(ae)) =>
                kinds += ((6, manyAvgs.find(_._1.semanticEquals(ae)).get._2))
              case ae @ AggregateExpression(a: Average, Complete, false, None, _)
                  if nullOk && a.evalMode == EvalMode.ANSI && a.child.dataType.isInstanceOf[DecimalType] &&
                    a.dataType.isInstanceOf[DecimalType] =>
                val at = a.child.dataType.asInstanceOf[DecimalType]
                decFactors(a.child) match {
                  case Some(fs) =>
                    val (xf, yf) = fs.partition(_._2 == sx)
                    def typ(c: (Int, Int)) = (if (c._2 == sx) xp else yp).output(c._1).dataType
                    for (count <- Seq(false, true)) {
                      manySums += ((xf.map(_._1), yf.map(_._1)))
                      manyCount += count
                      manyBits += (if (count) 0 else 1)
                      manyTypes += (if (count) (Nil, Nil) else (xf.map(typ), yf.map(typ)))
                      manyAggs += Literal(count)
                    }
                    manyNull = manyNull || fs.exists { c =>
                      val p = if (c._2 == sx) xp else yp
                      !notNull(p, p.output(c._1))
                    }
                    manyDecOf(manySums.size - 2) = (at.scale, math.min(38, at.precision + 10))
                    manyAvgs += ((ae, manySums.size - 2))
                    kinds += ((6, manySums.size - 2))
                  case _ => return None
                }
              case ae @ AggregateExpression(a: Average, Complete, false, None, _)
                  if nullOk && (a.child.dataType == DoubleType || a.child.dataType == IntegerType ||
                    a.child.dataType == LongType) && a.dataType == DoubleType =>
                val comb = combineOf(a.child)
                comb.map(_._1).orElse(factors(if (a.child.dataType == DoubleType) a.child else Cast(a.child, DoubleType))) match {
                  case Some(fs) =>
                    val (xf, yf) = fs.partition(_._2 == sx)
                    val bits = comb.map(_._2).getOrElse(0)
                    def typ(f: (Int, Int)) = (if (f._2 == sx) xp else yp).output(f._1).dataType
                    for (count <- Seq(false, true)) {
                      manySums += ((xf.map(_._1), yf.map(_._1)))
                      manyCount += count
                      manyBits += (if (count) 0 else bits)
                      manyTypes += (if (!count && bits > 0) (xf.map(typ), yf.map(typ)) else (Nil, Nil))
                      manyAggs += Literal(count)
                    }
                    comb.foreach(c => manyCombineOf(manySums.size - 2) = c._3)
                    manyAvgs += ((ae, manySums.size - 2))
                    kinds += ((6, manySums.size - 2))
                  case None => return None
                }
              case ae: AggregateExpression if manyStats.exists(_._1.semanticEquals(ae)) =>
                kinds += ((7, manyStats.indexWhere(_._1.semanticEquals(ae))))
              case ae @ AggregateExpression(f, Complete, false, None, _) if nullOk && TesseraCross.statOp(f) > 0 =>
                val op = TesseraCross.statOp(f)
                def arg(e: Expression): Option[(Int, Int)] = e match {
                  case c: Cast if c.dataType == DoubleType => pos(c.child).filter { case (i, side) =>
                    val t = (if (side == sx) xp else yp).output(i).dataType
                    (t == IntegerType || t == ShortType || t == ByteType) && t == c.child.dataType
                  }
                  case _ => None
                }
                val as = f.children.map(arg)
                if (as.exists(_.isEmpty)) return None
                val cs = as.map(_.get)
                val zero = if (op != 7) null else f.asInstanceOf[Corr].evaluateExpression.collectFirst {
                  case d: Divide => d.withNewChildren(Seq(Literal(0.0), Literal(0.0)))
                }.getOrElse(return None)
                val fs = cs.distinct
                val (xf, yf) = fs.partition(_._2 == sx)
                def typ(c: (Int, Int)) = (if (c._2 == sx) xp else yp).output(c._1).dataType
                def power(c: (Int, Int), ex: Int, ey: Int) =
                  (if (c == cs.head) ex else 0) + (if (cs.size > 1 && c == cs(1)) ey else 0)
                val terms = if (op <= 4) Seq((1, 0), (2, 0)) else Seq((1, 0), (2, 0), (0, 1), (0, 2), (1, 1))
                val at = for ((ex, ey) <- terms) yield {
                  manySums += ((xf.map(_._1), yf.map(_._1)))
                  manyCount += false
                  manyBits += 1
                  manyTypes += ((xf.map(typ), yf.map(typ)))
                  manyAggs += Literal(false)
                  manyPowOf(manySums.size - 1) = (xf.map(power(_, ex, ey)), yf.map(power(_, ex, ey)))
                  manySums.size - 1
                }
                manySums += ((xf.map(_._1), yf.map(_._1)))
                manyCount += true
                manyBits += 0
                manyTypes += ((Nil, Nil))
                manyAggs += Literal(true)
                manyNull = manyNull || fs.exists { c =>
                  val p = if (c._2 == sx) xp else yp
                  !notNull(p, p.output(c._1))
                }
                manyStats += ((ae, (op, (if (op <= 4) at ++ Seq(-1, -1, -1) else at) :+ (manySums.size - 1), zero)))
                kinds += ((7, manyStats.size - 1))
              case ae: AggregateExpression if manyAggs.exists(_.semanticEquals(ae)) =>
                kinds += ((5, manyAggs.indexWhere(_.semanticEquals(ae))))
              case ae @ AggregateExpression(f, Complete, false, None, _)
                  if nullOk && (f.isInstanceOf[Min] || f.isInstanceOf[Max]) =>
                val child = f.children.head
                def intCol(e: Expression): Option[(Int, Int)] = pos(e).filter { case (i, side) =>
                  val t = (if (side == sx) xp else yp).output(i).dataType
                  t == LongType || t == IntegerType
                }
                val comb = combineOf(child)
                val cols: Option[(Seq[(Int, Int)], Int)] = if (comb.isDefined) comb.map(c => (c._1, c._2)) else child match {
                  case d if d.dataType == DoubleType => factors(d).map(fs => (fs, 0))
                  case m: Multiply if m.evalContext.evalMode == EvalMode.ANSI && (m.dataType == LongType || m.dataType == IntegerType) &&
                      m.left.dataType == m.dataType && m.right.dataType == m.dataType =>
                    (intCol(m.left), intCol(m.right)) match {
                      case (Some(a), Some(b)) if (a._2 == sx) != (b._2 == sx) => Some((Seq(a, b), if (m.dataType == LongType) 64 else 32))
                      case _ => None
                    }
                  case c if c.dataType == LongType || c.dataType == IntegerType => intCol(c).map(a => (Seq(a), 1))
                  case c if isTemporal(c.dataType) =>
                    pos(c).filter { case (i, side) => (if (side == sx) xp else yp).output(i).dataType == c.dataType }
                      .map(a => (Seq(a), 1))
                  case c if isDec18(c.dataType) =>
                    pos(c).filter { case (i, side) => (if (side == sx) xp else yp).output(i).dataType == c.dataType }
                      .map(a => (Seq(a), 1))
                  case c if c.dataType == StringType =>
                    pos(c).filter { case (i, side) => (if (side == sx) xp else yp).output(i).dataType == StringType }
                      .map(a => (Seq(a), 1))
                  case _ => None
                }
                cols match {
                  case Some((fs, bits)) =>
                    val (xf, yf) = fs.partition(_._2 == sx)
                    def typ(f: (Int, Int)) = (if (f._2 == sx) xp else yp).output(f._1).dataType
                    manySums += ((xf.map(_._1), yf.map(_._1)))
                    manyCount += false
                    manyBits += bits
                    manyTypes += (if (bits > 0) (xf.map(typ), yf.map(typ)) else (Nil, Nil))
                    if (bits > 0) manyNull = manyNull || fs.exists { f =>
                      val p = if (f._2 == sx) xp else yp
                      !notNull(p, p.output(f._1))
                    }
                    manyOpOf(manySums.size - 1) = if (f.isInstanceOf[Min]) 1 else 2
                    comb.foreach(c => manyCombineOf(manySums.size - 1) = c._3)
                    manyAggs += ae
                    kinds += ((5, manySums.size - 1))
                  case None => return None
                }
              case ae @ AggregateExpression(c: Count, Complete, false, None, _) if nullOk && c.children.size == 1 =>
                pos(c.children.head) match {
                  case Some((i, side)) =>
                    manySums += (if (side == sx) (Seq(i), Nil) else (Nil, Seq(i)))
                    manyCount += true
                    manyBits += 0
                    manyTypes += ((Nil, Nil))
                    manyNull = true
                    manyAggs += ae
                    kinds += ((5, manySums.size - 1))
                  case None => return None
                }
              case ae @ AggregateExpression(f: Sum, Complete, false, None, _)
                  if nullOk && f.dataType == LongType && f.evalContext.evalMode == EvalMode.ANSI =>
                def intCol(e: Expression): Option[(Int, Int)] = pos(e).filter { case (i, side) =>
                  val t = (if (side == sx) xp else yp).output(i).dataType
                  t == LongType || t == IntegerType
                }
                val comb = combineOf(f.child)
                val cols: Option[(Seq[(Int, Int)], Int)] = if (comb.isDefined) comb.map(c => (c._1, c._2)) else f.child match {
                  case m: Multiply if m.evalContext.evalMode == EvalMode.ANSI && (m.dataType == LongType || m.dataType == IntegerType) &&
                      m.left.dataType == m.dataType && m.right.dataType == m.dataType =>
                    (intCol(m.left), intCol(m.right)) match {
                      case (Some(a), Some(b)) if (a._2 == sx) != (b._2 == sx) => Some((Seq(a, b), if (m.dataType == LongType) 64 else 32))
                      case _ => intCol(m).map(a => (Seq(a), 1))
                    }
                  case Cast(c, LongType, _, _) if c.dataType == IntegerType => intCol(c).map(a => (Seq(a), 1))
                  case c if c.dataType == LongType || c.dataType == IntegerType => intCol(c).map(a => (Seq(a), 1))
                  case _ => None
                }
                cols match {
                  case Some((fs, bits)) =>
                    val (xf, yf) = fs.partition(_._2 == sx)
                    def typ(f: (Int, Int)) = (if (f._2 == sx) xp else yp).output(f._1).dataType
                    manySums += ((xf.map(_._1), yf.map(_._1)))
                    manyCount += false
                    manyBits += bits
                    manyTypes += ((xf.map(typ), yf.map(typ)))
                    manyNull = manyNull || fs.exists { f =>
                      val p = if (f._2 == sx) xp else yp
                      !notNull(p, p.output(f._1))
                    }
                    comb.foreach(c => manyCombineOf(manySums.size - 1) = c._3)
                    manyAggs += ae
                    kinds += ((5, manySums.size - 1))
                  case None => return None
                }
              case ae @ AggregateExpression(f: Sum, Complete, false, None, _)
                  if nullOk && f.evalContext.evalMode == EvalMode.ANSI && f.dataType.isInstanceOf[DecimalType] =>
                def dp(t: DataType) = t.asInstanceOf[DecimalType].precision
                def ds(t: DataType) = t.asInstanceOf[DecimalType].scale
                val cols = decFactors(f.child)
                val at = f.child.dataType
                cols match {
                  case Some(fs) if dp(at) <= 38 && f.dataType == DecimalType(math.min(38, dp(at) + 10), ds(at)) =>
                    val (xf, yf) = fs.partition(_._2 == sx)
                    def typ(c: (Int, Int)) = (if (c._2 == sx) xp else yp).output(c._1).dataType
                    manySums += ((xf.map(_._1), yf.map(_._1)))
                    manyCount += false
                    manyBits += 1
                    manyTypes += ((xf.map(typ), yf.map(typ)))
                    manyNull = manyNull || fs.exists { c =>
                      val p = if (c._2 == sx) xp else yp
                      !notNull(p, p.output(c._1))
                    }
                    manyDecOf(manySums.size - 1) = (ds(at), dp(f.dataType))
                    manyAggs += ae
                    kinds += ((5, manySums.size - 1))
                  case _ => return None
                }
              case ae @ AggregateExpression(f: Sum, Complete, false, None, _) if f.dataType == DoubleType =>
                val comb = combineOf(f.child)
                comb.map(_._1).orElse(factors(f.child)) match {
                  case Some(fs) =>
                    val (xf, yf) = fs.partition(_._2 == sx)
                    manySums += ((xf.map(_._1), yf.map(_._1)))
                    manyCount += false
                    manyBits += 0
                    manyTypes += ((Nil, Nil))
                    comb.foreach(c => manyCombineOf(manySums.size - 1) = c._3)
                    manyAggs += ae
                    kinds += ((5, manySums.size - 1))
                  case None => return None
                }
              case ae @ AggregateExpression(c: Count, Complete, true, None, _) if nullOk && c.children.size == 1 =>
                pos(c.children.head) match {
                  case Some((i, side)) =>
                    val p = if (side == sx) xp else yp
                    val t = p.output(i).dataType
                    if (t != LongType && t != IntegerType && t != DoubleType && t != FloatType && !isTemporal(t) && !isDec18(t) &&
                        t != StringType) return None
                    manySums += (if (side == sx) (Seq(i), Nil) else (Nil, Seq(i)))
                    manyCount += false
                    manyBits += 1
                    manyTypes += (if (side == sx) (Seq(t), Nil) else (Nil, Seq(t)))
                    manyNull = manyNull || !notNull(p, p.output(i))
                    manyDistinctOf(manySums.size - 1) = if (side == sx) 1 else 2
                    manyAggs += ae
                    kinds += ((5, manySums.size - 1))
                  case None => return None
                }
              case ae @ AggregateExpression(f: Sum, Complete, true, None, _)
                  if nullOk && f.evalContext.evalMode == EvalMode.ANSI =>
                val col = f.child match {
                  case Cast(c, LongType, _, _) if c.dataType == IntegerType => pos(c)
                  case c => pos(c)
                }
                col match {
                  case Some((i, side)) =>
                    val p = if (side == sx) xp else yp
                    val t = p.output(i).dataType
                    val dec = isDec18(t) && f.dataType == DecimalType(t.asInstanceOf[DecimalType].precision + 10,
                      t.asInstanceOf[DecimalType].scale)
                    if (!(t == IntegerType && f.dataType == LongType) && !dec) return None
                    manySums += (if (side == sx) (Seq(i), Nil) else (Nil, Seq(i)))
                    manyCount += false
                    manyBits += 1
                    manyTypes += (if (side == sx) (Seq(t), Nil) else (Nil, Seq(t)))
                    manyNull = manyNull || !notNull(p, p.output(i))
                    manyDistinctOf(manySums.size - 1) = (if (side == sx) 1 else 2) + 4
                    if (dec) manyDecOf(manySums.size - 1) = (t.asInstanceOf[DecimalType].scale, f.dataType.asInstanceOf[DecimalType].precision)
                    manyAggs += ae
                    kinds += ((5, manySums.size - 1))
                  case None => return None
                }
              case _ => return None
            }
        }
      } else for (inner <- parts) {
        pos(inner) match {
          case Some((i, s)) if s == sx && xIdx.contains(i) => kinds += ((0, xIdx.indexOf(i)))
          case Some((i, s)) if s != sx && yIdx.contains(i) => kinds += ((1, yIdx.indexOf(i)))
          case Some(_) => return None
          case None =>
            inner match {
              case ae: AggregateExpression if countAgg.exists(_.semanticEquals(ae)) => kinds += ((2, 0))
              case ae: AggregateExpression if sumAgg.exists(_.semanticEquals(ae)) => kinds += ((3, 0))
              case AggregateExpression(c: Count, Complete, true, None, _) if countAgg.isEmpty && c.children.size == 1 &&
                  kx.size == 1 && pos(c.children.head).exists { case (i, s) => if (s == sx) i == kx(0) else i == ky(0) } =>
                distinct = true
                countAgg = Some(inner)
                kinds += ((2, 0))
              case AggregateExpression(c: Count, Complete, false, None, _) if countAgg.isEmpty && c.children.size == 1 &&
                  TesseraStrategy.countsAll(c.children.head, l, r) &&
                  !(outer && pos(c.children.head).exists(_._2 != sx)) =>
                countAgg = Some(inner)
                kinds += ((2, 0))
              case ae: AggregateExpression if avgAgg.exists(_.semanticEquals(ae)) => kinds += ((4, 0))
              case AggregateExpression(s: Sum, Complete, false, None, _) if sumAgg.isEmpty =>
                val sm = s.evalContext.evalMode
                if (!arg(s.child, (m, vt, wt) => TesseraEvalModes.ok(s, m, isInt(vt), vt == LongType && wt == LongType,
                           vt == ShortType || wt == ShortType),
                         t => sm != EvalMode.TRY && t != ShortType && (!isInt(t) || t == LongType || sm == EvalMode.ANSI),
                         sm == EvalMode.ANSI)) return None
                aggType = s.dataType
                sumAgg = Some(inner)
                sumType = aggType
                kinds += ((3, 0))
              case AggregateExpression(a: Average, Complete, false, None, _) if avgAgg.isEmpty =>
                if (!arg(a.child, (m, vt, wt) => TesseraEvalModes.okAvg(m, isInt(vt), vt == ShortType || wt == ShortType),
                         _ => true, ansi) || (a.dataType != DoubleType && !a.dataType.isInstanceOf[DecimalType])) return None
                avgAnsi = a.evalMode == EvalMode.ANSI
                avgAgg = Some(inner)
                kinds += ((4, 0))
              case _ => return None
            }
        }
      }
      if (countAgg.isEmpty && sumAgg.isEmpty && avgAgg.isEmpty && !differ) return None
      if (avgAgg.isDefined && distinct) return None
      val two = differ || Seq(countAgg, sumAgg, avgAgg).count(_.isDefined) >= 2 || avgAgg.isDefined
      if (!two) {
        for (i <- kinds.indices if kinds(i)._1 == 3) kinds(i) = (2, 0)
        if (countAgg.isDefined) aggType = LongType
      } else {
        aggType = LongType
        if (sumAgg.isEmpty) sumType = if (dec) DecimalType(38, decScale) else if (vInt) LongType else DoubleType
        if (sumType != LongType && sumType != DoubleType && !(dec && sumType.isInstanceOf[DecimalType])) return None
      }
      if (aggType != LongType && aggType != DoubleType && !(dec && aggType.isInstanceOf[DecimalType])) return None
      val symmetric = !differ && errCols.isEmpty && TesseraStrategy.sameInput(xp, yp) && kx == ky && xIdx == yIdx && xNull == yNull &&
        (if (hasValue) vIdx >= 0 && vIdx == wIdx else true)
      if (SQLConf.get.getConfString("spark.tessera.verbose", "false").toBoolean) {
        System.err.println(s"tessera: general form: same input ${TesseraStrategy.sameInput(xp, yp)}, keys $kx / $ky, " +
          s"groups $xIdx / $yIdx, NULLs $xNull / $yNull, weights $vIdx / $wIdx: symmetric $symmetric")
        if (!TesseraStrategy.sameInput(xp, yp)) {
          System.err.println("tessera: x input " + TesseraStrategy.unstage(xp).canonicalized.treeString.replace('\n', ' '))
          System.err.println("tessera: y input " + TesseraStrategy.unstage(yp).canonicalized.treeString.replace('\n', ' '))
        }
      }
      val proj = if (!project) None else {
        val internal: Seq[Attribute] = parts.toSeq.zipWithIndex.map {
          case (a: AttributeReference, _) => a
          case (p, i) => AttributeReference(s"tessera_part$i", p.dataType, p.nullable)()
        }
        def toInternal(e: Expression): Expression = e.transformDown {
          case x if parts.exists(_.semanticEquals(x)) => internal(parts.indexWhere(_.semanticEquals(x)))
        }
        val list: Seq[NamedExpression] = agg.aggregateExpressions.zip(outs).map {
          case (a: Alias, o) => Alias(toInternal(o), a.name)(exprId = a.exprId, qualifier = a.qualifier,
                                                              explicitMetadata = a.explicitMetadata)
          case (ne, o) => Alias(toInternal(o), ne.name)(exprId = ne.exprId, qualifier = ne.qualifier)
        }
        Some((internal, list))
      }
      if (hasValue && errCols.nonEmpty) return None
      if (outer || rowOps.nonEmpty || errCols.nonEmpty) {
        if (manySums.isEmpty) {
          manySums += ((Nil, Nil))
          manyCount += true
          manyBits += 0
          manyTypes += ((Nil, Nil))
          manyAggs += Literal(true)
          manyNull = true
        }
        manyNull = manyNull || outer
      }
      if (nullOk && !manyNull && manyOpOf.isEmpty && rowOps.isEmpty && manyCombineOf.isEmpty && manyDistinctOf.isEmpty &&
          errCols.isEmpty && manyStats.isEmpty) return None
      if ((manyNull || manyDistinctOf.nonEmpty) && manySums.size > 64) return None
      if (errCols.nonEmpty && (manySums.isEmpty || manySums.size > 63)) return None
      val padAt: Map[Int, Any] = if (!outer) Map.empty else weightCols.flatMap { case (e, a) =>
        val i = yp.output.indexWhere(_.exprId == a.exprId)
        if (i >= 0 && e.references.subsetOf(padded)) padValue(e).filter(_ != null).map(i -> _) else None
      }.toMap
      def padDouble(v: Any): Double = v match { case d: Double => d; case i: Int => i.toDouble; case l: Long => l.toDouble }
      def padLong(v: Any): Long = v match { case i: Int => i.toLong; case l: Long => l; case _ => 1L }
      val outerGiven = manySums.indices.map(m => outer && manySums(m)._2.nonEmpty && manySums(m)._2.forall(padAt.contains))
      if (manyDistinctOf.exists { case (m, _) => outerGiven(m) }) return None
      if (manyDecOf.exists { case (m, _) => outerGiven(m) }) return None
      if (manyPowOf.keys.exists(outerGiven)) return None
      val outerNull = manySums.indices.filter(m => manySums(m)._2.nonEmpty && !outerGiven(m))
        .foldLeft(0L)((acc, m) => acc | (1L << m))
      val outerV = if (!outerGiven.contains(true)) Nil else manySums.indices.map { m =>
        if (!outerGiven(m) || manyCount(m)) 1.0 else manySums(m)._2.map(i => padDouble(padAt(i))).product }
      val outerIV = if (!outerGiven.contains(true)) Nil else manySums.indices.map { m =>
        if (!outerGiven(m) || manyCount(m)) 1L else padLong(padAt(manySums(m)._2.last)) }
      val spec = TesseraCrossSpec(kinds.toSeq, kx.toSeq, ky.toSeq, kxTypes, kyTypes, xIdx, yIdx, xTypes, yTypes, vIdx, wIdx,
        if (vIdx >= 0) xp.output(vIdx).dataType else if (wIdx >= 0) yp.output(wIdx).dataType else NullType,
        if (wIdx >= 0) yp.output(wIdx).dataType else if (vIdx >= 0) xp.output(vIdx).dataType else NullType,
        aggType, hasValue, vInt = hasValue && vInt, ansi = ansi, distinctKeys = distinct, filters = filters.toSeq,
        two = two, sumType = sumType, symmetric = symmetric, sumCheck = sumAgg.isDefined, dec = dec, decScale = decScale,
        avgAnsi = avgAnsi, decArgPrec = decArgPrec, xNull = xNull, yNull = yNull, manySums = manySums.toSeq,
        manyNull = manyNull, manyCount = manyCount.toSeq, manyBits = manyBits.toSeq, manyTypes = manyTypes.toSeq,
        manyOps = if (manyOpOf.isEmpty) Nil else manySums.indices.map(i => manyOpOf.getOrElse(i, 0)),
        manyCombine = if (manyCombineOf.isEmpty) Nil else manySums.indices.map(i => manyCombineOf.getOrElse(i, 0)),
        manyDistinct = if (manyDistinctOf.isEmpty) Nil else manySums.indices.map(i => manyDistinctOf.getOrElse(i, 0)), outer = outer,
        rowOps = rowOps.toSeq, rowX = rowX.toSeq, rowY = rowY.toSeq, manyOuterNull = outerNull, manyOuterV = outerV, manyOuterIV = outerIV,
        yOuter = if (!outer) Nil else yIdx.map { i =>
          padGroups.find(_.exprId == yp.output(i).exprId).flatMap(a => padValue(a.child))
            .orElse(if (isOne(yp.output(i))) Some(0L) else None).orNull
        }, rowErrX = errX.map(_._1), rowErrY = errY.map(_._1), raiseX = errX.map(_._2), raiseY = errY.map(_._2), scalar = scalar,
        manyDec = if (manyDecOf.isEmpty) Nil else manySums.indices.map(i => manyDecOf.getOrElse(i, (-1, 0))),
        manyPow = if (manyPowOf.isEmpty) Nil else manySums.indices.map(i => manyPowOf.getOrElse(i, (Nil, Nil))),
        manyStat = manyStats.map(_._2).toSeq)
      if (manyBits.exists(_ > 0) && filters.nonEmpty && (filters.size != 1 || spec.xDict || spec.yDict)) return None
      Some((spec, xp, yp, proj, if (sx == 0) j.left else j.right, if (sx == 0) j.right else j.left))
    case _ => None
  }

  def collect(plan: SparkPlan, kIdx: Seq[Int], kTypes: Seq[DataType], gIdx: Seq[Int], gTypes: Seq[DataType], vIdx: Int,
              vType: DataType, hasValue: Boolean, vInt: Boolean, gNull: Seq[Boolean],
              many: Seq[Seq[Int]] = Nil, manyNull: Boolean = false, manyCount: Seq[Boolean] = Nil,
              manyIsInt: Seq[Boolean] = Nil, manyTypes: Seq[Seq[DataType]] = Nil,
              keepNullKeys: Boolean = false, fIdx: Seq[Int] = Nil, fType: Seq[DataType] = Nil,
              errIdx: Seq[Int] = Nil, fDist: Seq[Boolean] = Nil, manyPow: Seq[Seq[Int]] = Nil): Array[TesseraPart] = {
    val kBytes = !(kIdx.size == 1 && heldAsLong(kTypes.head))
    val gBytes = !(gIdx.size == 1 && heldAsLong(gTypes.head)) || gNull.contains(true)
    val gTuple = gIdx.size > 1 || gNull.contains(true)
    plan.execute().mapPartitions { it =>
      val k = new ArrayBuilder.ofLong; val x = new ArrayBuilder.ofLong; val v = new ArrayBuilder.ofDouble
      val iv = new ArrayBuilder.ofLong
      val mv = new ArrayBuilder.ofDouble
      val mn = new ArrayBuilder.ofLong
      val manyInt = manyIsInt.contains(true)
      val mi = new ArrayBuilder.ofLong
      val kb = new ByteArrayOutputStream(); val xb = new ByteArrayOutputStream()
      val ko = new ArrayBuilder.ofInt; val xo = new ArrayBuilder.ofInt
      ko += 0; xo += 0
      val textAt = textSums(manyTypes)
      val textIdx = Array.tabulate(many.size)(m => textAt.indexOf(m))
      val textBytes = textAt.map(_ => new ByteArrayOutputStream()).toArray
      val textOffs = textAt.map { _ => val o = new ArrayBuilder.ofInt; o += 0; o }.toArray
      def bytes(r: InternalRow, idx: Seq[Int], types: Seq[DataType], b: ByteArrayOutputStream, o: ArrayBuilder.ofInt,
                tuple: Boolean, nulls: Seq[Boolean]): Unit = {
        if (!tuple) {
          val u = bytesOf(r, idx.head, types.head)
          b.write(u, 0, u.length)
        } else TesseraTuple.encode(r, idx, types, b, nulls)
        o += b.size()
      }
      var n = 0
      val nk = new ArrayBuilder.ofInt
      var nNull = 0
      val fb = new ArrayBuilder.ofLong
      var errRow: InternalRow = null
      it.foreach { r =>
        val nullF = fIdx.indices.exists(c => r.isNullAt(fIdx(c)) && !(fDist.nonEmpty && fDist(c)))
        val nullKey = nullF || kIdx.exists(r.isNullAt)
        if (!nullKey || keepNullKeys) {
          for (c <- fIdx.indices) fb += (if (nullF) 0L else if (r.isNullAt(fIdx(c))) Long.MinValue else rowKey(r, fIdx(c), fType(c)))
          if (gIdx.indices.exists(c => !gNull(c) && r.isNullAt(gIdx(c))) || (vIdx >= 0 && r.isNullAt(vIdx)))
            throw new IllegalArgumentException("tessera: NULL group keys or values are not supported")
          if (nullKey) {
            nk += n
            nNull += 1
            if (kBytes) {
              if (kIdx.size > 1) for (t <- kTypes) {
                val w = if (t == StringType || isTextKey(t)) 4 else 8
                kb.write(new Array[Byte](w), 0, w)
              }
              ko += kb.size()
            } else k += 0L
          } else if (kBytes) bytes(r, kIdx, kTypes, kb, ko, kIdx.size > 1, Nil) else k += int(r, kIdx.head, kTypes.head)
          if (gBytes) bytes(r, gIdx, gTypes, xb, xo, gTuple, gNull) else x += int(r, gIdx.head, gTypes.head)
          if (hasValue && vInt) iv += (if (vIdx >= 0) int(r, vIdx, vType) else 1L)
          else if (hasValue) v += (if (vIdx < 0) 1.0 else r.getDouble(vIdx))
          var mask = 0L
          for ((fs, m) <- many.zipWithIndex) {
            var d = 1.0
            var isNull = false
            val types = manyTypes.lift(m).getOrElse(Nil)
            var iv = 1L
            val pw = manyPow.lift(m).getOrElse(Nil)
            for ((f, c) <- fs.zipWithIndex if !isNull) {
              if (r.isNullAt(f)) {
                if (!manyNull) throw new IllegalArgumentException("tessera: NULL group keys or values are not supported")
                isNull = true
              } else if (textIdx(m) >= 0) {
                val u = bytesOf(r, f, StringType)
                textBytes(textIdx(m)).write(u, 0, u.length)
              } else if (types.nonEmpty && pw.isEmpty) iv = int(r, f, types(c))
              else if (types.nonEmpty) {
                val w = if (pw(c) > 0) int(r, f, types(c)) else 1L
                iv *= (if (pw(c) == 2) w * w else w)
              } else if (!manyCount.lift(m).getOrElse(false)) d *= r.getDouble(f)
            }
            if (textIdx(m) >= 0) textOffs(textIdx(m)) += textBytes(textIdx(m)).size()
            if (manyInt) mi += (if (!manyIsInt.lift(m).getOrElse(false) || isNull) 0L else iv)
            if (isNull) {
              mask |= 1L << m
              d = 0.0
            }
            mv += d
          }
          if (errIdx.exists(i => !r.isNullAt(i) && r.getBoolean(i))) {
            mask |= 1L << 63
            if (errRow == null) errRow = r.copy()
          }
          if (manyNull || errIdx.nonEmpty) mn += mask
          n += 1
        }
      }
      Iterator(TesseraPart(n, if (kBytes) null else k.result(), if (kBytes) kb.toByteArray else null,
        if (kBytes) ko.result() else null, if (gBytes) null else x.result(), if (gBytes) xb.toByteArray else null,
        if (gBytes) xo.result() else null, if (hasValue && !vInt) v.result() else null,
        if (hasValue && vInt) iv.result() else null, if (many.nonEmpty) mv.result() else null,
        if (manyNull || errIdx.nonEmpty) mn.result() else null, if (manyInt) mi.result() else null,
        if (nNull > 0) nk.result() else null, if (fIdx.nonEmpty) fb.result() else null,
        if (textAt.nonEmpty) textAt.indices.map(t => (textBytes(t).toByteArray, textOffs(t).result())).toArray else null,
        errRow))
    }.collect()
  }
}

case class TesseraCrossExec(output: Seq[Attribute], spec: TesseraCrossSpec, left: SparkPlan, right: SparkPlan)
    extends BinaryExecNode {

  override protected def withNewChildrenInternal(newLeft: SparkPlan, newRight: SparkPlan): SparkPlan =
    copy(left = newLeft, right = newRight)

  override def simpleString(maxFields: Int): String =
    s"TesseraExec(cross product, agg=${if (spec.kinds.exists(_._1 == 4)) "AVG(a.v * b.w)" else if (spec.hasValue) "SUM(a.v * b.w)" else if (spec.distinctKeys) "COUNT(DISTINCT k)" else "COUNT(*)"}" +
      (if (spec.outer) ", left join" else "") + (if (spec.rowOps.nonEmpty) s", ${spec.rowOps.size} condition(s) on the pairs of rows" else "") + (if (spec.kx.size > 1) s", ${spec.kx.size}-column key" else "") +
      (if (spec.filters.nonEmpty) s", ${spec.filters.size} row filters" else "") +
      (if (spec.minValue > 0) s", prune below ${spec.minValue}" else "") + (if (spec.topk > 0) s", top ${spec.topk}" else "") + (if (spec.groupTopk > 0) s", rank ${spec.groupTopk}" else "") + ")"

  override protected def doExecute(): RDD[InternalRow] = {
    val s = spec
    val kStr = s.kStr
    val xStr = s.xDict
    val yStr = s.yDict
    val xNull = s.xNull
    val yNull = s.yNull
    val c = SQLConf.get
    val verbose = c.getConfString("spark.tessera.verbose", "false").toBoolean
    var t0 = System.nanoTime()
    def phase(name: String): Unit = if (verbose) {
      val t1 = System.nanoTime()
      System.err.println(f"tessera: general form: $name ${(t1 - t0) / 1e9}%.3f s")
      t0 = t1
    }
    val nMany = s.manySums.size
    val xs = TesseraCross.collect(left, s.kx, s.kxTypes, s.xIdx, s.xTypes, s.vIdx, s.vType, s.hasValue, s.vInt, xNull,
      s.manySums.map(_._1), s.manyNull, s.manyCount, s.manyBits.map(_ > 0), s.manyTypes.map(_._1), s.outer,
      s.rowX, s.rowX.map(left.output(_).dataType), s.rowErrX, fDist = s.rowOps.map(_ == 6), manyPow = s.manyPow.map(_._1))
    val ys = if (s.symmetric) Array.empty[TesseraPart]
             else TesseraCross.collect(right, s.ky, s.kyTypes, s.yIdx, s.yTypes, s.wIdx, s.wType, s.hasValue, s.vInt, yNull,
               s.manySums.map(_._2), s.manyNull, s.manyCount, s.manyBits.map(_ > 0), s.manyTypes.map(_._2),
               fIdx = s.rowY, fType = s.rowY.map(right.output(_).dataType),
               errIdx = s.rowErrY, fDist = s.rowOps.map(_ == 6), manyPow = s.manyPow.map(_._2))
    phase(s"collect (symmetric ${s.symmetric})")
    val threads = TesseraConf.threads(c)
    val alive = org.apache.spark.sql.tessera.TesseraStatement.alive(sparkContext)
    def bytesOf(ps: Array[TesseraPart], key: Boolean) = ps.toSeq.filter(_.n > 0).map(p => if (key) (p.kBytes, p.kOffs, p.n) else (p.xBytes, p.xOffs, p.n))
    val kPack = if (kStr && s.kx.size > 1 && s.kyTypes.forall(TesseraCross.heldAsLong))
                  TesseraPacking.of(bytesOf(xs, true) ++ bytesOf(ys, true), s.kxTypes, Nil) else null
    val xPack = if (xStr) TesseraPacking.of(bytesOf(xs, false), s.xTypes, xNull) else null
    val none = if (!s.outer) null else {
      val nullRow = new GenericInternalRow(if (s.yIdx.isEmpty) 0 else s.yIdx.max + 1)
      for ((i, c) <- s.yIdx.zipWithIndex if c < s.yOuter.size && s.yOuter(c) != null) nullRow.update(i, s.yOuter(c))
      val ob = new ByteArrayOutputStream()
      TesseraTuple.encode(nullRow, s.yIdx, s.yTypes, ob, yNull)
      ob.toByteArray
    }
    val yPack = if (s.symmetric) xPack else if (yStr) TesseraPacking.of(bytesOf(ys, false) ++
      (if (none == null) Nil else Seq((none, Array(0, none.length), 1))), s.yTypes, yNull) else null
    val xUse = xStr && xPack == null
    val yUse = yStr && yPack == null
    phase(s"pack (keys ${kPack != null}, x ${xPack != null}, y ${yPack != null})")
    val h = TesseraRun.handle(if (s.symmetric) TesseraNative.create(s.hasValue) else TesseraNative.createCross(s.hasValue),
      "query handle")
    var dk, dx, dy = 0L
    val dm = new Array[Long](nMany)
    try {
      for (m <- 0 until nMany if s.manyCoded(m)) dm(m) = TesseraRun.handle(TesseraNative.dictNew(), "dictionary")
      if (kStr && kPack == null) dk = TesseraRun.handle(TesseraNative.dictNew(), "dictionary")
      if (xUse) dx = TesseraRun.handle(TesseraNative.dictNew(), "dictionary")
      if (yUse && !s.symmetric) dy = TesseraRun.handle(TesseraNative.dictNew(), "dictionary")
      def codes(d: Long, b: Array[Byte], o: Array[Int], n: Int): Array[Long] = {
        val out = new Array[Long](n)
        if (TesseraNative.dictCode(d, b, o, n, out) != 0) throw new IllegalStateException("tessera: out of memory (dictionary)")
        out
      }
      def keys(p: TesseraPart) = if (kPack != null) kPack.pack(p.kBytes, p.kOffs, p.n)
                                 else if (kStr) codes(dk, p.kBytes, p.kOffs, p.n) else p.k
      def textCodes(p: TesseraPart, types: Seq[Seq[DataType]]): Unit = if (p.text != null)
        for ((m, t) <- TesseraCross.textSums(types).zipWithIndex) {
          val c = codes(dm(m), p.text(t)._1, p.text(t)._2, p.n)
          var i = 0
          while (i < p.n) { p.manyI(i * nMany + m) = c(i); i += 1 }
        }
      val xTextTypes = s.manyTypes.map(_._1); val yTextTypes = s.manyTypes.map(_._2)
      if (nMany > 0) {
        val pairOp = if (s.filters.size == 1 && !xStr && !yStr) s.filters.head._3 match {
          case 0 => 1; case 1 => 2; case 2 => 3; case 3 => 4; case _ => 5
        } else 0
        TesseraNative.setMany(h, nMany, pairOp)
        if (s.rowOps.nonEmpty) TesseraNative.setManyRowFilters(h, s.rowOps.map(o => if (o == 6) 5 else o).toArray)
        for (m <- s.manyBits.indices if s.manyBits(m) > 0) TesseraNative.setManyInt(h, m, true)
        for (m <- s.manyOps.indices if s.manyOps(m) != 0) TesseraNative.setManyOp(h, m, s.manyOps(m))
        for (m <- s.manyCombine.indices if s.manyCombine(m) != 0) TesseraNative.setManyCombine(h, m, s.manyCombine(m))
        for (m <- s.manyDistinct.indices if s.manyDistinct(m) != 0) TesseraNative.setManyDistinct(h, m, s.manyDistinct(m))
      }
      for (p <- xs if p.n > 0) {
        val k = keys(p)
        val x = if (xPack != null) xPack.pack(p.xBytes, p.xOffs, p.n) else if (xStr) codes(dx, p.xBytes, p.xOffs, p.n) else p.x
        textCodes(p, xTextTypes)
        if (p.nullKeys != null) {
          val isNull = new Array[Boolean](p.n)
          p.nullKeys.foreach(i => isNull(i) = true)
          def take(a: Array[Long], per: Int, want: Boolean): Array[Long] = if (a == null) null else {
            val out = new ArrayBuilder.ofLong
            var i = 0
            while (i < p.n) {
              if (isNull(i) == want) { var c = 0; while (c < per) { out += a(i * per + c); c += 1 } }
              i += 1
            }
            out.result()
          }
          def takeD(a: Array[Double], per: Int, want: Boolean): Array[Double] = if (a == null) null else {
            val out = new ArrayBuilder.ofDouble
            var i = 0
            while (i < p.n) {
              if (isNull(i) == want) { var c = 0; while (c < per) { out += a(i * per + c); c += 1 } }
              i += 1
            }
            out.result()
          }
          val nn = p.nullKeys.length
          if ((p.n > nn && (TesseraNative.addMany2(h, false, take(k, 1, false), take(x, 1, false), takeD(p.many, nMany, false),
                 take(p.manyI, nMany, false), take(p.manyNulls, 1, false), p.n - nn, nMany) != 0 ||
                 (p.f != null && TesseraNative.addManyFilter(h, false, take(p.f, s.rowOps.size, false), p.n - nn) != 0))) ||
              TesseraNative.addManyNullKey(h, take(x, 1, true), takeD(p.many, nMany, true), take(p.manyI, nMany, true),
                take(p.manyNulls, 1, true), nn, nMany) != 0 ||
              (p.f != null && TesseraNative.addManyFilter(h, false, take(p.f, s.rowOps.size, true), nn) != 0))
            throw new IllegalStateException("tessera: out of memory (rows)")
        } else if ((if (nMany > 0) TesseraNative.addMany2(h, false, k, x, p.many, p.manyI, p.manyNulls, p.n, nMany)
             else if (s.vInt) TesseraNative.addI64(h, k, x, p.iv, p.n) else TesseraNative.add(h, k, x, p.v, p.n)) != 0 ||
            (p.f != null && TesseraNative.addManyFilter(h, false, p.f, p.n) != 0))
          throw new IllegalStateException("tessera: out of memory (rows)")
      }
      for (p <- ys if p.n > 0) {
        val k = keys(p)
        val y = if (yPack != null) yPack.pack(p.xBytes, p.xOffs, p.n) else if (yStr) codes(dy, p.xBytes, p.xOffs, p.n) else p.x
        textCodes(p, yTextTypes)
        if ((if (nMany > 0) TesseraNative.addMany2(h, true, k, y, p.many, p.manyI, p.manyNulls, p.n, nMany)
             else if (s.vInt) TesseraNative.addYI64(h, k, y, p.iv, p.n) else TesseraNative.addY(h, k, y, p.v, p.n)) != 0 ||
            (p.f != null && TesseraNative.addManyFilter(h, true, p.f, p.n) != 0))
          throw new IllegalStateException("tessera: out of memory (rows)")
      }
      if (s.outer) {
        val o = Array(0, none.length)
        val group = if (yPack != null) yPack.pack(none, o, 1)(0) else codes(dy, none, o, 1)(0)
        TesseraNative.setManyOuter(h, group, s.manyOuterNull)
        if (s.manyOuterV.nonEmpty) TesseraNative.setManyOuterValues(h, s.manyOuterV.toArray, s.manyOuterIV.toArray)
      }
      if (xUse) TesseraNative.setXDict(h, dx)
      if (yUse && !s.symmetric) TesseraNative.setYDict(h, dy)
      for (m <- 0 until nMany if dm(m) != 0L && s.manyText(m) != 0) TesseraNative.setManyDict(h, m, dm(m), s.manyText(m))
      phase("code and add")
      if (s.distinctKeys) TesseraNative.setDistinctKeys(h, true)
      if (s.two && nMany == 0) TesseraNative.setTwo(h, true)
      val rowSums = s.vInt && s.ansi && !s.dec && s.filters.nonEmpty
      val pvt = if (s.vIdx >= 0) s.vType else s.wType
      if (rowSums) TesseraNative.setPairFilter(h, new TesseraPairFilter(h, s, xPack, yPack), if (pvt == LongType) 64 else 32)
      if (s.groupTopk > 0) TesseraNative.setGroupTop(h, s.groupTopk, s.groupOf)
      if (s.dec) TesseraNative.setSumLimit(h, math.pow(10.0, math.min(38, s.decArgPrec + 10)))
      else if (s.vInt) TesseraNative.setSumLimit(h, math.pow(2.0, 63))
      val marked = (xs ++ ys).exists(_.errRow != null)
      if (marked) TesseraNative.setManyRowErrors(h, true)
      TesseraRun.run(h, alive, TesseraNative.run(h, 0, true, s.minValue, s.topk, threads, -1L, verbose))
      phase("run")
      if (marked && (TesseraNative.floatErrors(h) & 4) != 0) {
        for ((ps, raise, child) <- Seq((xs, s.raiseX, left), (ys, s.raiseY, right)); p <- ps if p.errRow != null; e <- raise)
          BindReferences.bindReference(e, child.output).eval(p.errRow)
        throw org.apache.spark.sql.tessera.TesseraErrors.arithmeticOverflow("integer overflow", "try_add")
      }
      if (s.vInt && s.ansi && !s.dec) TesseraEvalModes.check(h, pvt, s.sumCheck && !rowSums)
      val avgSums = s.kinds.collect { case (6, i) => i }.toSet
      val statSums = s.manyStat.flatMap(_._2).toSet
      for (m <- s.manyBits.indices if s.manyBits(m) > 0 && s.manyDec.nonEmpty && s.manyDec(m)._1 >= 0) {
        if ((TesseraNative.manyOverflow(h, m, 0, 128) & 2) != 0)
          throw org.apache.spark.sql.tessera.TesseraErrors.arithmeticOverflow("Overflow in sum of decimals",
            if (avgSums(m)) "try_avg" else "try_sum")
      }
      for (m <- s.manyBits.indices if s.manyBits(m) > 0 && !(s.manyDec.nonEmpty && s.manyDec(m)._1 >= 0) && !statSums(m)) {
        val bits = if (s.manyBits(m) >= 16) s.manyBits(m) else 0
        val ov = TesseraNative.manyOverflow(h, m, bits, if (avgSums(m)) 0 else 64)
        val how = if (s.manyCombine.isEmpty) 0 else s.manyCombine(m)
        if ((ov & 1) != 0)
          throw org.apache.spark.sql.tessera.TesseraErrors.arithmeticOverflow(s"${if (bits == 64) "long" else "integer"} overflow",
            if (how == 0) "try_multiply" else if (how == 1) "try_add" else "try_subtract")
        if ((ov & 2) != 0) throw org.apache.spark.sql.tessera.TesseraErrors.arithmeticOverflow("long overflow", "try_add")
      }
      val general = TesseraNative.general(h)
      val xDict = if (xUse) sparkContext.broadcast((TesseraNative.xStringBytes(h), TesseraNative.xStringOffsets(h))) else null
      val yDict = if (yUse && s.symmetric) xDict
                  else if (yUse) sparkContext.broadcast((TesseraNative.yStringBytes(h), TesseraNative.yStringOffsets(h))) else null
      val textDict = if ((0 until nMany).exists(s.manyText(_) != 0)) sparkContext.broadcast(Array.tabulate(nMany)(m =>
                       if (s.manyText(m) != 0) (TesseraNative.dictStringBytes(dm(m)), TesseraNative.dictStringOffsets(dm(m)))
                       else null)) else null
      val chunks = ArrayBuffer[(Array[Long], Array[Long], Array[Long], Array[Double], Int, Array[Long], Array[Long])]()
      val wideRows = s.dec || rowSums
      val viPer = if (nMany > 0) (if (s.manyBits.exists(_ > 0)) 2 * nMany else 0) else if (general && !s.two) 0 else 1
      val vdPer = if (nMany > 0) nMany else if (general || s.two) 1 else 0
      val hiOn = wideRows || s.manyNull
      val rowBytes = 8L * (2 + (if (s.two) 1 else 0) + viPer + vdPer + (if (hiOn) 1 else 0))
      val msgBytes = sparkContext.getConf.getSizeAsMb("spark.rpc.message.maxSize", "128") << 20
      val rows = math.max(1L, math.min(1L << 20, msgBytes / 2 / rowBytes)).toInt
      var done = false
      while (!done) {
        TesseraRun.check(alive)
        val a = new Array[Long](rows); val b = new Array[Long](rows)
        val cnt = if (s.two) new Array[Long](rows) else null
        val vi = if (viPer > 0) new Array[Long](rows * viPer) else null
        val vd = if (vdPer > 0) new Array[Double](rows * vdPer) else null
        val hi = if (hiOn) new Array[Long](rows) else null
        val n = if (nMany > 0) TesseraNative.nextMany2(h, a, b, cnt, vd, vi, hi, nMany)
                else if (wideRows && s.two) TesseraNative.next2Wide(h, a, b, cnt, hi, vi, vd)
                else if (wideRows) TesseraNative.next128(h, a, b, hi, vi)
                else if (s.two) TesseraNative.next2(h, a, b, cnt, vi, vd) else TesseraNative.next(h, a, b, vi, vd)
        def cut(v: Array[Long], per: Int): Array[Long] = if (v == null || n == rows) v else java.util.Arrays.copyOf(v, n * per)
        def cutD(v: Array[Double], per: Int): Array[Double] = if (v == null || n == rows) v else java.util.Arrays.copyOf(v, n * per)
        if (n > 0) chunks += ((cut(a, 1), cut(b, 1), cut(vi, viPer), cutD(vd, vdPer), n, cut(cnt, 1), cut(hi, 1)))
        done = n < rows
      }
      phase(s"fetch (${chunks.map(_._5.toLong).sum} rows in ${chunks.size} chunks)")
      val types = output.map(_.dataType).toArray
      if (s.scalar && chunks.isEmpty) {
        val zero = s.kinds.map {
          case (2, _) => true
          case (5, i) => s.manyCount.lift(i).getOrElse(false) || s.manyDistinct.lift(i).exists(d => d == 1 || d == 2)
          case _ => false
        }
        return sparkContext.parallelize(Seq(0), 1).mapPartitions { _ =>
          val row = new GenericInternalRow(types.length)
          for (col <- types.indices) row.update(col, if (zero(col)) 0L else null)
          Iterator.single(UnsafeProjection.create(types)(row))
        }
      }
      sparkContext.parallelize(chunks.toSeq, math.max(1, chunks.size)).mapPartitions { it =>
        val proj = UnsafeProjection.create(types)
        val row = new GenericInternalRow(types.length)
        val (xb, xo) = if (xUse) xDict.value else (null, null)
        val (yb, yo) = if (yUse) yDict.value else (null, null)
        val td = if (textDict != null) textDict.value else null
        def cols(v: Long, dict: Boolean, b: Array[Byte], o: Array[Long], t: Seq[DataType], nulls: Seq[Boolean]): Array[Any] =
          TesseraPairFilter.cols(v, dict, b, o, t, nulls)
        def typed(v: Any, t: DataType): Any = v match {
          case l: Long => if (t == LongType || t == TimestampType || t == TimestampNTZType) l else if (t == ShortType) l.toShort
                          else l.toInt
          case other => other
        }
        def pass(a: Any, b: Any, op: Int): Boolean = TesseraPairFilter.pass(a, b, op)
        def longSum(hi: Array[Long], lo: Array[Long], q: Int): Long = {
          if (rowSums && hi(q) != (lo(q) >> 63))
            throw org.apache.spark.sql.tessera.TesseraErrors.arithmeticOverflow("long overflow", "try_add")
          lo(q)
        }
        def sum128(hi: Array[Long], lo: Array[Long], q: Int): Decimal = {
          val u = if (hi(q) == (lo(q) >> 63)) java.math.BigInteger.valueOf(lo(q))
                  else java.math.BigInteger.valueOf(hi(q)).shiftLeft(64)
                    .add(new java.math.BigInteger(java.lang.Long.toUnsignedString(lo(q))))
          Decimal(new java.math.BigDecimal(u, s.decScale))
        }
        def decSum(hi: Array[Long], lo: Array[Long], q: Int, ansi: Boolean, suggest: String): Decimal = {
          val d = sum128(hi, lo, q)
          if (d.toJavaBigDecimal.unscaledValue.abs.compareTo(java.math.BigInteger.TEN.pow(math.min(38, s.decArgPrec + 10))) < 0) d
          else if (ansi) throw org.apache.spark.sql.tessera.TesseraErrors.arithmeticOverflow("Overflow in sum of decimals", suggest)
          else null
        }
        def fit(d: Decimal, t: DataType, ansi: Boolean): Decimal = {
          val dt = t.asInstanceOf[DecimalType]
          if (d == null) null else org.apache.spark.sql.tessera.TesseraErrors.toPrecision(d, dt.precision, dt.scale, !ansi)
        }
        it.flatMap { case (a, b, vi, vd, n, cnt, hi) =>
          (0 until n).iterator.flatMap { q =>
            val xc = if (xPack != null) xPack.unpack(a(q)) else cols(a(q), xStr, xb, xo, s.xTypes, xNull)
            val yc = if (yPack != null) yPack.unpack(b(q)) else cols(b(q), yStr, yb, yo, s.yTypes, if (s.symmetric) xNull else yNull)
            if (!s.filters.forall { case (xi, yi, op) => pass(xc(xi), yc(yi), op) }) Iterator.empty
            else {
              for (col <- types.indices) {
                row.update(col, s.kinds(col) match {
                  case (0, i) => typed(xc(i), s.xTypes(i))
                  case (1, j) => typed(yc(j), s.yTypes(j))
                  case (5, i) if s.manyNull && (hi(q) >> i & 1L) == 1L =>
                    if (s.manyCount(i) || (s.manyDistinct.nonEmpty && (s.manyDistinct(i) == 1 || s.manyDistinct(i) == 2))) 0L else null
                  case (5, i) if s.manyCount.nonEmpty && s.manyCount(i) => vd(q * nMany + i).toLong
                  case (5, i) if td != null && td(i) != null =>
                    val (b, o) = td(i)
                    val c = vi(2 * (q * nMany + i)).toInt
                    UTF8String.fromBytes(b, o(c).toInt, (o(c + 1) - o(c)).toInt)
                  case (5, i) if s.manyOps.nonEmpty && s.manyOps(i) != 0 && s.manyBits(i) > 0 &&
                      (types(col) == IntegerType || types(col) == DateType) =>
                    vi(2 * (q * nMany + i)).toInt
                  case (5, i) if s.manyOps.nonEmpty && s.manyOps(i) != 0 && s.manyBits(i) > 0 &&
                      types(col).isInstanceOf[DecimalType] =>
                    val dt = types(col).asInstanceOf[DecimalType]
                    Decimal(vi(2 * (q * nMany + i)), dt.precision, dt.scale)
                  case (5, i) if s.manyDec.nonEmpty && s.manyDec(i)._1 >= 0 =>
                    val k = 2 * (q * nMany + i)
                    val lo = vi(k); val hw = vi(k + 1)
                    val u = if (hw == (lo >> 63)) java.math.BigInteger.valueOf(lo)
                            else java.math.BigInteger.valueOf(hw).shiftLeft(64).add(new java.math.BigInteger(java.lang.Long.toUnsignedString(lo)))
                    if (u.abs.compareTo(java.math.BigInteger.TEN.pow(s.manyDec(i)._2)) >= 0)
                      throw org.apache.spark.sql.tessera.TesseraErrors.arithmeticOverflow("Overflow in sum of decimals", "try_sum")
                    Decimal(new java.math.BigDecimal(u, s.manyDec(i)._1), s.manyDec(i)._2, s.manyDec(i)._1)
                  case (5, i) if s.manyBits.nonEmpty && s.manyBits(i) > 0 => vi(2 * (q * nMany + i))
                  case (7, t) =>
                    val (op, ix, zero) = s.manyStat(t)
                    val k = q * nMany
                    val pairs = if (s.manyNull && (hi(q) >> ix(5) & 1L) == 1L) 0L else vd(k + ix(5)).toLong
                    if (pairs == 0L || (pairs == 1L && op != 1 && op != 3 && op != 5)) null
                    else {
                      val w = new Array[Long](10)
                      for (j <- 0 until 5 if ix(j) >= 0) {
                        w(2 * j) = vi(2 * (k + ix(j)))
                        w(2 * j + 1) = vi(2 * (k + ix(j)) + 1)
                      }
                      val out = new Array[Double](1)
                      TesseraNative.stat(op, pairs, w, out) match {
                        case 0 => out(0)
                        case 2 => zero.eval(null)
                        case _ => null
                      }
                    }
                  case (6, i) if s.manyNull && (hi(q) >> i & 1L) == 1L => null
                  case (6, i) if s.manyDec.nonEmpty && s.manyDec(i)._1 >= 0 =>
                    val k = 2 * (q * nMany + i)
                    val lo = vi(k); val hw = vi(k + 1)
                    val u = if (hw == (lo >> 63)) java.math.BigInteger.valueOf(lo)
                            else java.math.BigInteger.valueOf(hw).shiftLeft(64).add(new java.math.BigInteger(java.lang.Long.toUnsignedString(lo)))
                    if (u.abs.compareTo(java.math.BigInteger.TEN.pow(s.manyDec(i)._2)) >= 0)
                      throw org.apache.spark.sql.tessera.TesseraErrors.arithmeticOverflow("Overflow in sum of decimals", "try_avg")
                    val sm = Decimal(new java.math.BigDecimal(u, s.manyDec(i)._1), s.manyDec(i)._2, s.manyDec(i)._1)
                    fit(sm / Decimal(vd(q * nMany + i + 1).toLong), types(col), true)
                  case (6, i) => vd(q * nMany + i) / vd(q * nMany + i + 1)
                  case (5, i) => vd(q * nMany + i)
                  case (2, _) if s.two => cnt(q)
                  case (3, _) if s.dec => fit(decSum(hi, vi, q, s.ansi, "try_sum"), types(col), s.ansi)
                  case (3, _) => if (s.sumType == DoubleType) vd(q) else longSum(hi, vi, q)
                  case (4, _) if s.dec =>
                    val sm = decSum(hi, vi, q, s.avgAnsi, "try_avg")
                    if (sm == null) null else fit(sm / Decimal(cnt(q)), types(col), s.avgAnsi)
                  case (4, _) => vd(q) / cnt(q).toDouble
                  case _ if s.dec => fit(decSum(hi, vi, q, s.ansi, "try_sum"), types(col), s.ansi)
                  case _ => if (s.aggType == DoubleType) (if (general) vd(q) else vi(q).toDouble)
                            else (if (general) math.round(vd(q)) else longSum(hi, vi, q))
                })
              }
              Iterator.single(proj(row))
            }
          }
        }
      }
    } finally {
      TesseraNative.free(h)
      if (dk != 0L) TesseraNative.dictFree(dk)
      if (dx != 0L) TesseraNative.dictFree(dx)
      if (dy != 0L) TesseraNative.dictFree(dy)
      dm.foreach(d => if (d != 0L) TesseraNative.dictFree(d))
    }
  }
}

case class TesseraExec(output: Seq[Attribute], spec: TesseraSpec, child: SparkPlan) extends UnaryExecNode {

  override protected def withNewChildInternal(newChild: SparkPlan): SparkPlan = copy(child = newChild)

  override def simpleString(maxFields: Int): String =
    s"TesseraExec(mode=${spec.mode}, agg=${if (spec.vIdx >= 0) "SUM(a.v * b.v)" else if (spec.distinctKeys) "COUNT(DISTINCT k)" else "COUNT(*)"}" +
      (if (spec.minValue > 0) s", prune below ${spec.minValue}" else "") + (if (spec.topk > 0) s", top ${spec.topk}" else "") + (if (spec.groupTopk > 0) s", rank ${spec.groupTopk}" else "") +
      (if (spec.simMeasure > 0) s", similarity=${spec.simMeasure} >= ${spec.minSim})" else ")")

  override protected def doExecute(): RDD[InternalRow] = {
    val s = spec
    val kStr = s.kType == StringType
    val xStr = s.xType == StringType
    val verbose = SQLConf.get.getConfString("spark.tessera.verbose", "false").toBoolean
    var t0 = System.nanoTime()
    def phase(name: String): Unit = if (verbose) {
      val t1 = System.nanoTime()
      System.err.println(f"tessera: self form: $name ${(t1 - t0) / 1e9}%.3f s")
      t0 = t1
    }
    val parts = child.execute().mapPartitions { it =>
      val k = new ArrayBuilder.ofLong; val x = new ArrayBuilder.ofLong; val v = new ArrayBuilder.ofDouble
      val iv = new ArrayBuilder.ofLong
      val kb = new ByteArrayOutputStream(); val xb = new ByteArrayOutputStream()
      val ko = new ArrayBuilder.ofInt; val xo = new ArrayBuilder.ofInt
      ko += 0; xo += 0
      def int(r: InternalRow, i: Int, t: DataType): Long = t match {
        case LongType | TimestampType | TimestampNTZType => r.getLong(i); case ShortType => r.getShort(i).toLong
        case _ => r.getInt(i).toLong
      }
      def str(r: InternalRow, i: Int, b: ByteArrayOutputStream, o: ArrayBuilder.ofInt): Unit = {
        val u = r.getUTF8String(i).getBytes
        b.write(u, 0, u.length)
        o += b.size()
      }
      var n = 0
      it.foreach { r =>
        if (!r.isNullAt(s.kIdx)) {
          if (r.isNullAt(s.xIdx) || (s.vIdx >= 0 && r.isNullAt(s.vIdx)))
            throw new IllegalArgumentException("tessera: NULL group keys or values are not supported")
          if (kStr) str(r, s.kIdx, kb, ko) else k += int(r, s.kIdx, s.kType)
          if (xStr) str(r, s.xIdx, xb, xo) else x += int(r, s.xIdx, s.xType)
          if (s.vIdx >= 0 && s.vInt) iv += int(r, s.vIdx, s.vType)
          else if (s.vIdx >= 0) v += (s.vType match {
            case DoubleType => r.getDouble(s.vIdx); case FloatType => r.getFloat(s.vIdx).toDouble
            case t => int(r, s.vIdx, t).toDouble
          })
          n += 1
        }
      }
      Iterator(TesseraPart(n, if (kStr) null else k.result(), if (kStr) kb.toByteArray else null,
        if (kStr) ko.result() else null, if (xStr) null else x.result(), if (xStr) xb.toByteArray else null,
        if (xStr) xo.result() else null, if (s.vIdx >= 0 && !s.vInt) v.result() else null,
        if (s.vIdx >= 0 && s.vInt) iv.result() else null))
    }.collect()
    phase(s"collect (${parts.map(_.n.toLong).sum} rows)")
    val c = SQLConf.get
    val threads = TesseraConf.threads(c)
    val alive = org.apache.spark.sql.tessera.TesseraStatement.alive(sparkContext)
    val h = TesseraRun.handle(TesseraNative.create(s.vIdx >= 0), "query handle")
    var dk, dx = 0L
    try {
      if (kStr) dk = TesseraRun.handle(TesseraNative.dictNew(), "dictionary")
      if (xStr) dx = TesseraRun.handle(TesseraNative.dictNew(), "dictionary")
      def codes(d: Long, b: Array[Byte], o: Array[Int], n: Int): Array[Long] = {
        val out = new Array[Long](n)
        if (TesseraNative.dictCode(d, b, o, n, out) != 0) throw new IllegalStateException("tessera: out of memory (dictionary)")
        out
      }
      for (p <- parts if p.n > 0) {
        val k = if (kStr) codes(dk, p.kBytes, p.kOffs, p.n) else p.k
        val x = if (xStr) codes(dx, p.xBytes, p.xOffs, p.n) else p.x
        if ((if (s.vInt) TesseraNative.addI64(h, k, x, p.iv, p.n) else TesseraNative.add(h, k, x, p.v, p.n)) != 0)
          throw new IllegalStateException("tessera: out of memory (rows)")
      }
      phase("code and add")
      if (xStr) TesseraNative.setXDict(h, dx)
      if (s.simMeasure > 0) TesseraNative.setSimilarity(h, s.simMeasure, s.minSim)
      if (s.distinctKeys) TesseraNative.setDistinctKeys(h, true)
      if (s.groupTopk > 0) TesseraNative.setGroupTop(h, s.groupTopk, s.groupOf)
      if (s.vInt) TesseraNative.setSumLimit(h, math.pow(2.0, 63))
      TesseraRun.run(h, alive, TesseraNative.run(h, s.mode, s.col0Smaller, s.minValue, s.topk, threads, -1L, verbose))
      phase("run")
      if (s.vInt && s.ansi) TesseraEvalModes.check(h, s.vType)
      val general = TesseraNative.general(h)
      val xDict = if (xStr) sparkContext.broadcast((TesseraNative.xStringBytes(h), TesseraNative.xStringOffsets(h)))
                  else null
      val chunks = ArrayBuffer[(Array[Long], Array[Long], Array[Long], Array[Double], Int)]()
      var done = false
      while (!done) {
        TesseraRun.check(alive)
        val a = new Array[Long](1 << 20); val b = new Array[Long](1 << 20)
        val vi = if (general) null else new Array[Long](1 << 20)
        val vd = if (general) new Array[Double](1 << 20) else null
        val n = TesseraNative.next(h, a, b, vi, vd)
        if (n > 0) chunks += ((a, b, vi, vd, n))
        done = n < a.length
      }
      phase(s"fetch (${chunks.map(_._5.toLong).sum} rows in ${chunks.size} chunks)")
      val types = output.map(_.dataType).toArray
      sparkContext.parallelize(chunks.toSeq, math.max(1, chunks.size)).mapPartitions { it =>
        val proj = UnsafeProjection.create(types)
        val row = new GenericInternalRow(types.length)
        val (db, dof) = if (xStr) xDict.value else (null, null)
        def key(x: Long): Any =
          if (xStr) UTF8String.fromBytes(db, dof(x.toInt).toInt, (dof(x.toInt + 1) - dof(x.toInt)).toInt)
          else if (s.xType == LongType || s.xType == TimestampType || s.xType == TimestampNTZType) x
          else if (s.xType == ShortType) x.toShort else x.toInt
        it.flatMap { case (a, b, vi, vd, n) =>
          (0 until n).iterator.map { q =>
            for (col <- types.indices) {
              row.update(col, s.kinds(col) match {
                case 0 => key(a(q))
                case 1 => key(b(q))
                case _ => if (s.aggType == DoubleType) (if (general) vd(q) else vi(q).toDouble)
                          else (if (general) math.round(vd(q)) else vi(q))
              })
            }
            proj(row)
          }
        }
      }
    } finally {
      TesseraNative.free(h)
      if (dk != 0L) TesseraNative.dictFree(dk)
      if (dx != 0L) TesseraNative.dictFree(dx)
    }
  }
}
