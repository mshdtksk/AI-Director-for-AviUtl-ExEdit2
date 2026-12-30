// AIに渡すツール定義 (Messages APIのtools配列のJSON)
// ※MSVCは1つの文字列リテラルの長さに上限がある為、2つに分けて連結している
#pragma once

inline const char* kToolsJson = R"JSON([
{
	"name": "get_project_info",
	"description": "現在のシーンの解像度・フレームレート・カーソル位置・全体の長さを取得する。編集で状況が変わった後の再確認用。",
	"input_schema": {"type": "object", "properties": {}}
},
{
	"name": "get_effect_items",
	"description": "エフェクト(メディアオブジェクト・フィルタ効果・プラグインやスクリプトが追加したものを含む)の設定項目の名前と種類を取得する。初めて値を設定するエフェクトは必ずこれで項目名を確認すること。",
	"input_schema": {
		"type": "object",
		"properties": {
			"effects": {"type": "array", "items": {"type": "string"}, "description": "エフェクト名 (環境情報のeffectsにある名前)"}
		},
		"required": ["effects"]
	}
},
{
	"name": "get_timeline",
	"description": "タイムライン上のオブジェクトの一覧 (レイヤー・開始/終了秒・エフェクト構成・テキスト内容) を取得する。既存のオブジェクトを編集・参照する前や、空いている場所を探す時に使う。",
	"input_schema": {
		"type": "object",
		"properties": {
			"start": {"type": "number", "description": "この秒以降に掛かるものに絞る (省略可)"},
			"end": {"type": "number", "description": "この秒より前に掛かるものに絞る (省略可)"},
			"layer": {"type": "integer", "description": "このレイヤーだけに絞る (省略可)"}
		}
	}
},
{
	"name": "get_object_detail",
	"description": "オブジェクト1個の全設定をエイリアス形式 (.objectファイルと同じ形式) のテキストで取得する。設定値の書き方 (移動の指定・色・選択肢など) を知りたい時は、実際のオブジェクトをこれで読むのが確実。",
	"input_schema": {
		"type": "object",
		"properties": {
			"layer": {"type": "integer"},
			"time": {"type": "number", "description": "そのオブジェクトが存在する時間(秒)"}
		},
		"required": ["layer", "time"]
	}
},
{
	"name": "get_media_info",
	"description": "動画・音声・画像ファイルの情報 (映像/音声の有無・長さ(秒)・解像度) を取得する。素材を配置する前に長さを知りたい時に使う。",
	"input_schema": {
		"type": "object",
		"properties": {
			"files": {"type": "array", "items": {"type": "string"}, "description": "ファイルのフルパス"}
		},
		"required": ["files"]
	}
},
{
	"name": "list_directory",
	"description": "フォルダの中のファイル名一覧を取得する。ユーザーが素材フォルダを指定した時に、その中の素材を探す為に使う。ユーザーが示していない場所を探索する目的では使わない。",
	"input_schema": {
		"type": "object",
		"properties": {"path": {"type": "string"}},
		"required": ["path"]
	}
},
{
	"name": "list_resources",
	"description": "フォント名・図形名・シーンチェンジ(ワイプ)名・シーン名の一覧を取得する。テキストのフォント、図形の種類、シーンチェンジの種類を選ぶ時に使う。",
	"input_schema": {
		"type": "object",
		"properties": {
			"kind": {"type": "string", "enum": ["fonts", "figures", "transitions", "scenes"]},
			"filter": {"type": "string", "description": "名前の部分一致で絞り込む (省略可)"}
		},
		"required": ["kind"]
	}
},
{
	"name": "output_video",
	"description": "現在のシーンを出力プラグインで動画ファイルに書き出す。ユーザーが書き出し・エンコード・保存を明示的に求めた時だけ使う。既存ファイルは上書きしない。出力は開始するだけで、完了は待たない。",
	"input_schema": {
		"type": "object",
		"properties": {
			"file": {"type": "string", "description": "出力ファイルのフルパス"},
			"output_plugin": {"type": "string", "description": "出力プラグイン名 (環境情報のinstalled_modulesでtypeがoutput_pluginのもの)"}
		},
		"required": ["file", "output_plugin"]
	}
},
{
	"name": "view_reference_video",
	"description": "参考動画(ユーザーが手本として示した動画ファイル)のフレームを画像として見る。動画の長さ・解像度・フレームレートも返る。times を省略すると start〜end (省略時は全体) を count 等分した位置のフレームを返す。detect_cuts を true にすると画面が大きく切り替わる時間 (カット) の一覧 cuts と、カットで区切った各場面の一覧 shots も返る (shots の motion は場面の中の動きの大きさ still / slow / fast、flash は場面の始まりが白や黒で飛んでいる時に white / black)。1回に見る枚数が少ないほど大きな画像になる (4枚以下: 長辺1024px、8枚以下: 768px、それ以上: 512px) ので、全体の把握は多めの枚数で、テロップの文字・色・配置の読み取りは枚数を絞って使う。音声は解析出来ない。",
	"input_schema": {
		"type": "object",
		"properties": {
			"file": {"type": "string", "description": "参考動画のフルパス"},
			"times": {"type": "array", "items": {"type": "number"}, "description": "見たい時間(秒)。最大16個"},
			"count": {"type": "integer", "description": "times を省略した時に等間隔で取り出す枚数 (1〜16、既定8)"},
			"start": {"type": "number", "description": "等間隔で取り出す範囲の開始(秒)"},
			"end": {"type": "number", "description": "等間隔で取り出す範囲の終了(秒)"},
			"detect_cuts": {"type": "boolean", "description": "カットの時間を検出するか。動画全体を走査するので少し時間が掛かる"}
		},
		"required": ["file"]
	}
},
{
	"name": "view_media_files",
	"description": "素材ファイル (写真・動画) の中身を縮小画像で見る。素材フォルダの中から、どの場面にどの素材を使うかを選ぶ時に使う。写真は1枚、動画は等間隔に frames_per_video 枚 (既定2) のフレームが返り、解像度と動画の長さも分かる。1回に12ファイルまで。ファイル数が少ないほど大きな画像になる。1本の動画を細かく見たい時 (使う区間を決める時など) は view_reference_video に素材のパスを渡すと、時間を指定して見られる。音声の中身は確認出来ない。",
	"input_schema": {
		"type": "object",
		"properties": {
			"files": {"type": "array", "items": {"type": "string"}, "description": "素材ファイルのフルパス。最大12個"},
			"frames_per_video": {"type": "integer", "description": "動画1本から取り出す枚数 (1〜4、既定2)"}
		},
		"required": ["files"]
	}
},
{
	"name": "create_cut_slots",
	"description": "場面の区切りの時間の一覧から、素材を入れる枠 (仮の図形。名前は「素材枠: カットN」) をまとめて作る。参考動画のカットを全部タイムラインに写す時に使う。cuts に view_reference_video の cuts を、先頭に動画の開始 (0)、末尾に動画の終わりの時間を足して渡すと、隣り合う時間の間が1つの枠になる。枠は layer と second_layer (省略時は layer+1) に交互に置かれる。カットが数百あっても1回で作れるので、途中で止めずに動画の最後まで作ること。既にオブジェクトがある時間は飛ばす。1回の呼び出しが1回分の「元に戻す」になる。",
	"input_schema": {
		"type": "object",
		"properties": {
			"cuts": {"type": "array", "items": {"type": "number"}, "description": "場面の区切りの時間 (秒)。最初の場面の開始と、最後の場面の終了を含める"},
			"layer": {"type": "integer", "description": "枠を置くレイヤー (1始まり、既定1)。テロップや装飾より下にする"},
			"second_layer": {"type": "integer", "description": "交互に置くもう1つのレイヤー (既定は layer+1)"},
			"first_number": {"type": "integer", "description": "枠の名前に付ける番号の始まり (既定1)"},
			"beat_grid": {
				"type": "object",
				"description": "cuts の代わりに (または併せて)、BGM の拍に合わせて区切りを作る。analyze_music の結果を使う。区間ごとに「何拍ごとに切り替えるか」を決める",
				"properties": {
					"beat_interval": {"type": "number", "description": "拍の間隔 (秒)"},
					"bpm": {"type": "number", "description": "beat_interval の代わりにテンポで指定する場合"},
					"first_beat": {"type": "number", "description": "拍を数え始める時間 (秒)。analyze_music の bar_start を渡すと、小節の頭で切り替わる"},
					"ranges": {
						"type": "array",
						"description": "区間ごとの切り替えの細かさ。区間は重ねず、曲の最初から最後まで隙間なく並べる",
						"items": {
							"type": "object",
							"properties": {
								"start": {"type": "number", "description": "区間の始まり (秒)"},
								"end": {"type": "number", "description": "区間の終わり (秒)"},
								"every_beats": {"type": "number", "description": "何拍ごとに切り替えるか。静かな所は 8 や 4、普通の所は 4 や 2、盛り上がる所は 2 や 1 (0.5 で半拍)"}
							},
							"required": ["start", "end", "every_beats"]
						}
					}
				},
				"required": ["first_beat", "ranges"]
			}
		},
		"required": []
	}
},
{
	"name": "place_materials",
	"description": "素材 (写真・動画) を、画面を埋める大きさと動きを付けてまとめて配置する。拡大率・位置・写真の向きの補正・動画の使う区間は自動で計算されるので、edit_timeline で1個ずつ数値を指定するより、こちらを使う。各 item は、target で既存の枠 (create_cut_slots で作った枠など) を指定すると、その枠と同じレイヤー・時間・長さで差し替える。target の代わりに layer・start・duration を指定すると新しく置く。1回に40個程度までにして、多い時は何回かに分ける (全部の枠を埋めるだけなら fill_empty_slots の方が早い)。同じ素材を何度使ってもよい (動画は clip_start を変える、写真は focus や motion を変える)。成功した分は件数だけ、問題があった分は problems に返る。1回の呼び出しが1回分の「元に戻す」になる。",
	"input_schema": {
		"type": "object",
		"properties": {
			"folder": {"type": "string", "description": "素材フォルダのフルパス。指定すると、各 item の file はファイル名だけで書ける (出力が短くなるので、件数が多い時は必ず使う)"},
			"items": {
				"type": "array",
				"items": {
					"type": "object",
					"properties": {
						"target": {"type": "object", "description": "差し替える枠。{\"layer\":番号,\"time\":その枠の中の時間(秒)}", "properties": {"layer": {"type": "integer"}, "time": {"type": "number"}}},
						"layer": {"type": "integer", "description": "新しく置く時のレイヤー (1始まり)"},
						"start": {"type": "number", "description": "新しく置く時の開始時間 (秒)"},
						"duration": {"type": "number", "description": "新しく置く時の長さ (秒)"},
						"file": {"type": "string", "description": "素材ファイルのフルパス"},
						"clip_start": {"type": "number", "description": "動画の素材の、使い始める時間 (秒)。既定0"},
						"fit": {"type": "string", "enum": ["cover", "contain"], "description": "cover: 画面を埋める (はみ出す分は切れる。既定) / contain: 素材全体を見せる (余白が出る)"},
						"focus_x": {"type": "number", "description": "はみ出す時に見せる位置。素材の左端が0、右端が1 (既定0.5)"},
						"focus_y": {"type": "number", "description": "はみ出す時に見せる位置。素材の上端が0、下端が1 (既定0.5)。縦長の素材で顔が上の方にある時は0.3など"},
						"motion": {"type": "string", "enum": ["none", "zoom_in", "zoom_out", "pan_left", "pan_right", "pan_up", "pan_down"], "description": "場面の中での動き。zoom_in: ゆっくり寄る / zoom_out: 引く / pan_*: その向きに流れる"},
						"amount": {"type": "number", "description": "動きの大きさ (%)。既定10。短い場面で勢いを出す時は20〜40"},
						"ease": {"type": "string", "enum": ["none", "in", "out", "in_out"], "description": "動きの緩急。out: 勢いよく動いて落ち着く (既定) / in: ゆっくり始まって加速 / in_out: 両方 / none: 等速"},
						"keep_effects": {"type": "boolean", "description": "target の枠に付いていたフィルタ効果 (ぼかし・揺れ・フェードなど) を、置いた素材へ引き継ぐか。既定 true"},
						"name": {"type": "string", "description": "オブジェクト名 (省略可)"}
					},
					"required": ["file"]
				}
			}
		},
		"required": ["items"]
	}
},
{
	"name": "fill_empty_slots",
	"description": "空いている枠 (素材がまだ入っていない仮の図形) を、渡した素材で全部埋める。枠が数百あっても1回で埋まる。素材は順番に繰り返し使われ、同じ素材が続かないように並び、動画は使う度に別の瞬間が、写真は使う度に別の動き (ズームやパン) が自動で割り当てられる。短い場面ほど動きが大きくなる。素材を枠に入れる時は、まずこれで全部の枠を埋めてから、こだわりたい場面だけ place_materials で個別に差し替える。枠とみなすのは、layers のレイヤーにある「図形の種類=背景」の図形のうち、名前が「素材枠」で始まるものか、色が 2b2f3a / 3d4354 (create_cut_slots の色) か colors で指定した色のもの。それ以外の色の背景 (意図して置いた白い背景など) は変えない。1回の呼び出しが1回分の「元に戻す」になる。",
	"input_schema": {
		"type": "object",
		"properties": {
			"folder": {"type": "string", "description": "素材フォルダのフルパス。指定すると、各素材の file はファイル名だけで書ける"},
			"materials": {
				"type": "array",
				"description": "使う素材。AviUtl2が読み込めないものは飛ばして unreadable に返す",
				"items": {
					"type": "object",
					"properties": {
						"file": {"type": "string", "description": "素材ファイルのフルパス"},
						"focus_x": {"type": "number", "description": "はみ出す時に見せる位置。左端0〜右端1 (既定0.5)"},
						"focus_y": {"type": "number", "description": "はみ出す時に見せる位置。上端0〜下端1 (既定0.5)。顔が上の方にある縦長の素材は0.3など"},
						"clip_ranges": {"type": "array", "description": "動画の素材で、使ってよい区間 [[開始秒, 終了秒], ...]。省略すると全体から選ぶ", "items": {"type": "array", "items": {"type": "number"}}}
					},
					"required": ["file"]
				}
			},
			"layers": {"type": "array", "items": {"type": "integer"}, "description": "枠があるレイヤー (1始まり)。既定は [1, 2]"},
			"start": {"type": "number", "description": "この時間 (秒) 以降に始まる枠だけを埋める。曲の区間ごとに、その区間に向く素材だけを入れる時に使う。省略すると最初から"},
			"end": {"type": "number", "description": "この時間 (秒) より前に始まる枠だけを埋める。省略すると最後まで"},
			"colors": {"type": "array", "items": {"type": "string"}, "description": "枠とみなす図形の色 (追加分)。名前の無い枠が別の色で作られている時に指定する"}
		},
		"required": ["materials"]
	}
},
)JSON" R"JSON(
{
	"name": "set_tempo_marks",
	"description": "タイムラインに BPM のグリッド (拍の目盛り) を設定し、指定の時間にマーク (メモ付きの目印) を付ける。analyze_music で曲を解析した後に呼ぶと、ユーザーがタイムライン上で拍と曲の区切りを目で見て、切り替えの位置を手で直せるようになる。マークのメモには先頭に「♪」が付く。clear_marks を true にすると、以前にこのツールが付けたマーク (♪ で始まるもの) だけを消してから付け直す (ユーザーが付けたマークは消さない)。グリッドとマークは「元に戻す」が効かないので、曲に合わせる依頼の時だけ使う。",
	"input_schema": {
		"type": "object",
		"properties": {
			"bpm": {"type": "number", "description": "テンポ (analyze_music の bpm)"},
			"beat": {"type": "integer", "description": "拍子 (1小節の拍の数)。既定4"},
			"offset": {"type": "number", "description": "グリッドの基準の時間 (秒)。analyze_music の bar_start を渡すと、小節線が曲の小節の頭に合う"},
			"marks": {
				"type": "array",
				"description": "付けるマーク。曲の区間の始まり (sections) や accents に、短いメモを付けて渡す (例: 「盛り上がり」「静か」「強い音」)",
				"items": {"type": "object", "properties": {"time": {"type": "number", "description": "時間 (秒)"}, "memo": {"type": "string"}}, "required": ["time"]}
			},
			"clear_marks": {"type": "boolean", "description": "true にすると、以前にこのツールが付けたマークを消してから付ける"}
		}
	}
},
{
	"name": "analyze_music",
	"description": "BGM (音声ファイル、または音声の入った動画ファイル) を解析して、テンポ (bpm)・拍の間隔 (beat_interval)・最初の拍 (first_beat)・小節の頭の推定 (bar_start)・曲の盛り上がりの区切り (sections: low / mid / high。区間ごとの役割 role = intro / verse / build / main / climax / break / outro と、合いそうな切り替えの細かさ cut_every_beats 付き)・特に強く鳴る瞬間 (accents)・曲調の推定 (mood: 速さ、激しさ、音色の明るさ、抑揚、調と長調・短調) を返す。BGM と同じフォルダに同じ名前の歌詞ファイルがあれば lyrics_file で返す。曲に合わせて場面を切り替える時、曲に合う構成を決める時に使う。拍の時間は first_beat + n × beat_interval。BGM がタイムラインの途中から置かれている時や、音声の途中から使われている時は、timeline_start と start を指定すると、返る時間がタイムライン上の時間になる。分かるのは音の特徴だけで、歌詞やセリフの言葉は聞き取れない (歌詞は read_lyrics でファイルから読む)。",
	"input_schema": {
		"type": "object",
		"properties": {
			"file": {"type": "string", "description": "音声か動画のファイルのフルパス"},
			"start": {"type": "number", "description": "音声の、解析を始める位置 (秒)。タイムライン上で音声の途中から使っている時 (再生位置) に指定。既定0"},
			"end": {"type": "number", "description": "音声の、解析を終える位置 (秒)。省略すると最後まで (最長20分)"},
			"timeline_start": {"type": "number", "description": "その音声がタイムライン上で始まる時間 (秒)。既定0"}
		},
		"required": ["file"]
	}
},
{
	"name": "read_lyrics",
	"description": "歌詞・セリフ・字幕のファイルを読む。時間付きの形式 (.srt / .vtt / .lrc) なら、各行の開始・終了時間と文が返る (timed: true)。ただのテキスト (.txt) なら行だけが返る。歌詞やセリフの内容に合う素材を選ぶ時や、テロップを作る時に使う。タイムライン上に既にあるテロップは、このツールではなく get_timeline の text で読める。",
	"input_schema": {
		"type": "object",
		"properties": {
			"file": {"type": "string", "description": "歌詞・字幕ファイルのフルパス"},
			"timeline_start": {"type": "number", "description": "その曲・音声がタイムライン上で始まる時間 (秒)。返る時間に足される。既定0"}
		},
		"required": ["file"]
	}
},
{
	"name": "retime_scenes",
	"description": "既にある場面 (素材や枠) を、新しい区切り (曲の構成) に合わせて組み直す。snap_cuts_to_beats が境目を少し寄せるだけなのに対して、こちらは場面の長さと数を変える。区切りは create_cut_slots と同じ cuts / beat_grid で渡す。場面は順番を保ったまま新しい区切りに割り当てられ、長さが変わる (中の素材・動き・付いている効果はそのまま)。場面が多すぎる時は余りを消し (素材の入っていない枠から先に消し、それでも多ければ全体から均等に間引く)、足りない時は間に空の枠 (素材枠) を作る。他のレイヤーの演出 (フラッシュ、フィルタオブジェクト、テロップ、シーンチェンジ) は、重なっていた場面と一緒に動き、消えた場面にだけ付いていた短い演出は消える。音声 (BGM) は動かさない。まず dry_run で、残る数・消える数・足される数を確かめてから実行する。1回の呼び出しが1回分の「元に戻す」になる。",
	"input_schema": {
		"type": "object",
		"properties": {
			"cuts": {"type": "array", "items": {"type": "number"}, "description": "新しい区切りの時間 (秒)。最初の場面の開始と最後の場面の終了を含める"},
			"beat_grid": {"type": "object", "description": "create_cut_slots の beat_grid と同じ形 ({beat_interval または bpm, first_beat, ranges: [{start, end, every_beats}]})。曲の区間ごとに切り替えの細かさを決める"},
			"layers": {"type": "array", "items": {"type": "integer"}, "description": "場面 (素材・枠) のあるレイヤー (1始まり)。既定は [1, 2]"},
			"surplus": {"type": "string", "enum": ["thin", "tail"], "description": "場面が多すぎる時の消し方。thin: 全体から均等に間引く (既定。流れを保つ) / tail: 後ろを削る"},
			"move_other_layers": {"type": "boolean", "description": "他のレイヤーの演出も一緒に動かすか。既定 true"},
			"dry_run": {"type": "boolean", "description": "true にすると何も変えず、結果の数だけを返す"}
		}
	}
},
)JSON" R"JSON({
	"name": "snap_cuts_to_beats",
	"description": "既にタイムラインにある場面の切り替え (素材や枠のオブジェクトの境目) を、近くの拍へ寄せる。参考動画などから作った場面割りを、BGM の拍に合わせ直す時に使う。場面の数・順番・中身 (素材、動画の使う区間、動き、効果) は変えず、開始と長さだけを数フレーム動かす。max_shift より遠い境目は動かさない。隣り合う場面の境目は一緒に動くので、隙間や重なりは出来ない。テロップや BGM のレイヤーは layers に入れない (歌に合わせてあるものがずれる)。",
	"input_schema": {
		"type": "object",
		"properties": {
			"beat_interval": {"type": "number", "description": "拍の間隔 (秒)。analyze_music の beat_interval"},
			"bpm": {"type": "number", "description": "beat_interval の代わりにテンポで指定する場合"},
			"first_beat": {"type": "number", "description": "最初の拍の時間 (秒)。analyze_music の first_beat"},
			"subdivision": {"type": "number", "description": "1: 拍に寄せる (既定) / 2: 拍とその真ん中 (半拍) に寄せる / 0.5: 2拍ごとに寄せる"},
			"max_shift": {"type": "number", "description": "動かす量の上限 (秒)。既定0.2"},
			"layers": {"type": "array", "items": {"type": "integer"}, "description": "素材・枠のあるレイヤー (1始まり)。既定 [1, 2]"},
			"start": {"type": "number", "description": "この時間 (秒) 以降に始まるオブジェクトだけ"},
			"end": {"type": "number", "description": "この時間 (秒) より前に始まるオブジェクトだけ"},
			"dry_run": {"type": "boolean", "description": "true にすると何も変えず、動く境目の数と最大の移動量だけを返す"}
		},
		"required": ["first_beat"]
	}
},
)JSON" R"JSON(
{
	"name": "search_catalog",
	"description": "AviUtl2 カタログ (配布されているプラグイン・スクリプト 約550件の一覧) を検索する。各パッケージの名前・種類・概要・タグと、このPCに導入済みかどうか (installed) が返る。「こういう演出がしたい」に合うパッケージを探す時、導入済みのパッケージに何があるかを確かめる時、ユーザーに導入を勧めるパッケージを探す時に使う。検索語は短い言葉を空白で区切る (どれかに当たれば見つかり、多く当たるほど上に来る)。何も指定しないと、人気順の一覧と、使えるタグの一覧が返る。導入されていないパッケージの効果は使えない (このツールは導入をしない)。",
	"input_schema": {
		"type": "object",
		"properties": {
			"query": {"type": "string", "description": "検索語。空白区切り。例: \"グリッチ\" \"モーションブラー ブラー\" \"歌詞 リリック\""},
			"tags": {"type": "array", "items": {"type": "string"}, "description": "このタグのどれかが付いたものだけ。例: エフェクト, アニメーション, テキスト, 色調整, 変形, ノイズ, グリッチ, トランジション, グロー, ぼかし, 音楽同期, BPM, カメラ"},
			"types": {"type": "array", "items": {"type": "string"}, "description": "この種類だけ。例: スクリプト, フィルタプラグイン, 汎用プラグイン, 入力プラグイン, 出力プラグイン"},
			"installed": {"type": "string", "enum": ["any", "yes", "no"], "description": "yes: 導入済みだけ / no: 未導入だけ / any: 両方 (既定)"},
			"limit": {"type": "integer", "description": "返す件数。既定15、最大40"}
		}
	}
},
{
	"name": "read_package_guide",
	"description": "カタログのパッケージの説明書 (配布者が書いた使い方) を読む。含まれる効果の名前、各設定項目の意味と値の範囲、おすすめの使い方が分かる。導入済みのパッケージの効果を初めて使う前に読むと、見た目を知らない効果でも狙い通りに設定出来る。長い説明書は一部ずつ返るので、必要な時だけ続きを読む。説明書に書かれた効果名は、get_effect_items で実際の名前と項目を確かめてから使う。",
	"input_schema": {
		"type": "object",
		"properties": {
			"id": {"type": "string", "description": "search_catalog が返した id"},
			"offset": {"type": "integer", "description": "読み始める位置 (文字数)。続きを読む時に next_offset を指定"},
			"max_chars": {"type": "integer", "description": "1回に読む文字数。既定6000、最大12000"}
		},
		"required": ["id"]
	}
},
)JSON" R"JSON(
{
	"name": "apply_to_objects",
	"description": "条件に合うオブジェクトすべてに、同じフィルタ効果・設定値・動きの緩急・フラッシュをまとめて付ける。対象が数百あっても1回で済むので、多くの場面に同じ演出を付ける時は edit_timeline で1個ずつ書かずにこれを使う。条件は全部を満たすものが対象になる。何も付けるものを指定しないか dry_run を付けると、条件に合う数だけを返す (先に数を確かめられる)。追加しようとした効果が既に付いているオブジェクトには重ねて追加せず、設定値だけを更新する。結果は件数と、種類ごとにまとめたエラーで返る。",
	"input_schema": {
		"type": "object",
		"properties": {
			"kinds": {"type": "array", "items": {"type": "string"}, "description": "対象にするオブジェクトの種類 (get_timeline の effects の先頭の名前)。既定は [\"動画ファイル\", \"画像ファイル\"] (素材だけ)。テキストなら [\"テキスト\"]、全部なら [\"*\"]"},
			"layers": {"type": "array", "items": {"type": "integer"}, "description": "対象のレイヤー (1始まり)。省略すると全レイヤー"},
			"start": {"type": "number", "description": "この時間 (秒) 以降に始まるオブジェクトだけ"},
			"end": {"type": "number", "description": "この時間 (秒) より前に始まるオブジェクトだけ"},
			"min_duration": {"type": "number", "description": "長さがこの秒数以上のものだけ"},
			"max_duration": {"type": "number", "description": "長さがこの秒数以下のものだけ (短い・速い場面だけに付ける時に使う)"},
			"at_times": {"type": "array", "items": {"type": "number"}, "description": "この時間 (秒) のどれかで始まるオブジェクトだけ (参考動画の flash の時間や、サビの頭の時間を渡す)"},
			"add_effects": {
				"type": "array",
				"description": "追加するフィルタ効果。名前と設定項目は get_effect_items で確かめたものを使う",
				"items": {
					"type": "object",
					"properties": {
						"effect": {"type": "string"},
						"values": {"type": "array", "items": {"type": "object", "properties": {"item": {"type": "string"}, "value": {"type": "string"}}, "required": ["item", "value"]}}
					},
					"required": ["effect"]
				}
			},
			"set_values": {
				"type": "array",
				"description": "既にあるエフェクトの設定値を変える。写真は「標準描画」、動画は「映像再生」のように対象の種類でエフェクト名が違う時は、両方を optional: true で並べる",
				"items": {
					"type": "object",
					"properties": {
						"effect": {"type": "string"},
						"item": {"type": "string"},
						"value": {"type": "string"},
						"optional": {"type": "boolean", "description": "true にすると、そのエフェクトが無いオブジェクトではエラーにせず飛ばす"}
					},
					"required": ["effect", "item", "value"]
				}
			},
			"remove_effects": {"type": "array", "items": {"type": "string"}, "description": "取り除くフィルタ効果の名前"},
			"ease": {"type": "string", "enum": ["none", "in", "out", "in_out"], "description": "既に付いている動き (直線移動) の緩急をまとめて変える。out: 勢いよく動いて落ち着く (減速) / in: ゆっくり始まって加速 / in_out: 両方 / none: 等速"},
			"flash": {
				"type": "object",
				"description": "対象の各オブジェクトの頭に、画面全体のフラッシュ (白や黒から素材へ抜ける) を置く。全部の場面に付けるとうるさいので、at_times などで絞って使う",
				"properties": {
					"layer": {"type": "integer", "description": "フラッシュを置くレイヤー (素材やテロップより上の、空いているレイヤー)"},
					"color": {"type": "string", "description": "色。既定 ffffff"},
					"duration": {"type": "number", "description": "長さ (秒)。既定 0.2"}
				},
				"required": ["layer"]
			},
			"dry_run": {"type": "boolean", "description": "true にすると何も変えず、条件に合う数だけを返す"}
		}
	}
},
{
	"name": "view_project_frames",
	"description": "編集中のシーンを実際に描画した画像を見る。作ったものが意図どおりの見た目か (文字が画面からはみ出していないか、重なり順、色、位置) を確かめる時や、参考動画と見比べる時に使う。フェードの途中は薄く写るので、効果が掛かっていない時間を選ぶこと。1回に8枚まで。枚数が少ないほど大きな画像になる。",
	"input_schema": {
		"type": "object",
		"properties": {
			"times": {"type": "array", "items": {"type": "number"}, "description": "見たい時間(秒)。最大8個"}
		},
		"required": ["times"]
	}
},
)JSON" R"JSON(
{
	"name": "edit_timeline",
	"description": "タイムラインを編集する。operations を順に実行し、1回の呼び出しが1回分の「元に戻す」になる。関連する操作はなるべく1回の呼び出しにまとめること。各操作の結果が results に同じ順で返る。失敗した操作があっても他の操作は反映される。\nop の種類:\n- create_object: オブジェクトを作成。effect (エフェクト名。例: テキスト, 図形。フィルタ効果やシーンチェンジを単独のオブジェクトとして置くことも出来る) / media_file (動画・画像・音声ファイルのフルパス) / alias (エイリアス形式のテキスト) のどれか1つと start を指定。duration は effect では必須、media_file では省略すると動画・音声は素材の長さ、画像は既定の長さになる。layer を省略すると重ならない一番番号の小さいレイヤーに置く。ref を付けると同じ呼び出しの後続の操作から target で参照出来る。values で設定値、name でオブジェクト名を同時に設定出来る。\n- set_values: target の設定値を変更。values を指定。\n- add_effect: target にフィルタ効果を追加。effect と、任意で values を指定 (valuesの各要素のeffectは省略する)。入出力の種類のエフェクト (図形・標準描画など) を指定した場合は差し替えになる。\n- remove_effect: target から effect を削除。\n- move_object: target を layer / start へ移動 (省略した方は現状維持)。\n- set_length: target の長さを duration (秒) に変更。\n- delete_object: target を削除。\n- replace_with_media: target (仮に置いた図形の枠など) を、同じレイヤー・同じ開始時間・同じ長さのまま media_file の素材に差し替える。values で拡大率や回転などを同時に設定出来る (元のオブジェクトの設定値やフィルタ効果は引き継がれないので、必要なものは values と add_effect で付け直す)。AviUtl2が読み込めない素材の場合は何も変えずにエラーを返す。\n- add_keyframe: target の time (秒) の位置に中間点を追加。\n- set_object_name: target の表示名を name に変更。\n- set_layer_name: layer の名前を name に変更。\n- set_cursor: 編集カーソルを time (秒) へ移動。\n- set_scene: シーンの解像度 (width,height) やフレームレート (rate,scale) を変更。「元に戻す」が効かないので、ユーザーが明示的に求めた時だけ使う。",
	"input_schema": {
		"type": "object",
		"properties": {
			"operations": {
				"type": "array",
				"items": {
					"type": "object",
					"properties": {
						"op": {"type": "string", "enum": ["create_object", "set_values", "add_effect", "remove_effect", "move_object", "set_length", "delete_object", "replace_with_media", "add_keyframe", "set_object_name", "set_layer_name", "set_cursor", "set_scene"]},
						"ref": {"type": "string", "description": "create_objectで作るオブジェクトに付ける、この呼び出しの中だけの識別名"},
						"target": {
							"type": "object",
							"description": "操作対象のオブジェクト。同じ呼び出しの中で作成したものは ref、既存のものは layer と time (そのオブジェクトが存在する時間) で指定",
							"properties": {
								"ref": {"type": "string"},
								"layer": {"type": "integer"},
								"time": {"type": "number"}
							}
						},
						"layer": {"type": "integer", "description": "レイヤー番号 (1始まり。番号が大きいほど手前に表示される)"},
						"start": {"type": "number", "description": "開始時間 (秒)"},
						"duration": {"type": "number", "description": "長さ (秒)"},
						"time": {"type": "number", "description": "時間 (秒)"},
						"effect": {"type": "string"},
						"media_file": {"type": "string"},
						"alias": {"type": "string"},
						"name": {"type": "string"},
						"values": {
							"type": "array",
							"items": {
								"type": "object",
								"properties": {
									"effect": {"type": "string", "description": "設定項目を持つエフェクト名。同じエフェクトが複数ある場合は \"ぼかし:1\" のように0始まりの番号を付ける"},
									"item": {"type": "string", "description": "設定項目名"},
									"value": {"type": "string", "description": "設定値 (エイリアス形式の文字列)"}
								},
								"required": ["item", "value"]
							}
						},
						"width": {"type": "integer"},
						"height": {"type": "integer"},
						"rate": {"type": "integer"},
						"scale": {"type": "integer"}
					},
					"required": ["op"]
				}
			}
		},
		"required": ["operations"]
	}
}
])JSON";
